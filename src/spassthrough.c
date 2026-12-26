#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/eventfd.h>

#include "log.h"
#include "sconfig.h"
#include "fastvideo.h"
#include "spassthrough.h"
#include "sfile.h"
#include "sdmabuf.h"

#define spassthrough_dbg(...)

static const char _spassthroughdir[] = "/tmp/fastvideo.spassthrough";
static const char spassthrough[] = "spassthrough";
static int spassthrough_loadjsonsettings(Passthrough_t *dev, void *entry);
static int _passthrough_setflags(Passthrough_t *dev, FrameBuffer_t *buffer, int split);

#define BUFFER_MAPPED 0x01
#define BUFFER_ALLOCATED 0x02
#define BUFFER_CREATED 0x04
typedef struct Passthrought_Buffer_s Passthrought_Buffer_t;
struct Passthrought_Buffer_s
{
	int mode;
};

#define MODE_SHOOT 0x01
#define MODE_SHOOTING 0x10
#define MODE_TEE 0x02
#define MODE_DRYRUN 0x04
#define MODE_COPY 0x08
#define MODE_MASTER 0x20

typedef struct Passthrough_s Passthrough_t;
struct Passthrough_s
{
	device_type_e type;
	Passthrough_config_t *config;
	Passthrough_t *dup;
	Passthrough_t *parent;
	const char *name;
	int nbuffers;
	void **mems;
	int *dmabufs;
	off_t *offsets;
	size_t size;
	int nsplits;
	FrameBuffer_t *buffers;
	FrameBuffer_t *curbuffer;
	FrameBuffer_t *published;
	int waiting;
	int state;
	struct
	{
		DeviceConf_t *config;
		void *dev;
		const FastVideoDevice_ops_t *ops;
	} branch;
	size_t (*copy)(void *, const char *const , char *, size_t, size_t);
	int (*setflags)(Passthrough_t *, FrameBuffer_t *, int);
	void *convert_ctx;
	struct{
		unsigned int numerator;
		unsigned int denominator;
	} resize;
	Passthrough_Control_t *controls;
	uint32_t periodic;
	int completion_fd;
};

int (*g_passthrough_setflags)(Passthrough_t *, FrameBuffer_t *, int) = _passthrough_setflags;

static FastVideoList_t *g_Converts = NULL;
void spassthrough_convert_append(Convert_t *convert)
{
	g_Converts = fastvideolist_append(g_Converts, convert);
}

Convert_t *spassthrough_convert_next(Convert_t *convert)
{
	if (convert == NULL && g_Converts)
		fastvideolist_reset(g_Converts);
	convert = fastvideolist_next(g_Converts);
	return convert;
}

EXT_API int spassthrough_loadjsonconfiguration(void *arg, void *entry);

DeviceConf_t * spassthrough_createconfig(const char *name)
{
	Passthrough_config_t *config = calloc(1, sizeof(*config));
	config->parent.name = spassthrough;
	config->transfer.name = spassthrough;
#ifdef HAVE_JANSSON
	config->parent.ops.loadconfiguration = spassthrough_loadjsonconfiguration;
#endif
	if (sconfig_option(name, "copy"))
		config->mode |= MODE_COPY;
	if (sconfig_option(name, "dryrun"))
		config->mode |= MODE_DRYRUN;
	if (sconfig_option(name, "master"))
		config->mode |= MODE_MASTER;
	if (sconfig_option(name, "shoot"))
		config->mode |= MODE_DRYRUN | MODE_SHOOT;
	return &config->parent;
}

static ssize_t _passthrough_copy(Passthrough_t *dev, FrameBuffer_t *src, FrameBuffer_t *dst, size_t bytesused)
{
	size_t expected = bytesused;
	if (!dev->copy)
	{
		dst->mem = src->mem;
		dst->dma_buf = src->dma_buf;
		return src->bytesused;
	}
	expected *= dev->resize.numerator;
	expected /= dev->resize.denominator;
	if (dst->size < expected)
		return -1;
	void *srcmem = NULL;
	if (src->mem)
		srcmem = src->mem;
	if (src->dma_buf)
		sdmabuf_sync(src->dma_buf, 1);
	if (dst->dma_buf)
		sdmabuf_sync(dst->dma_buf, 1);
	bytesused = dev->copy(dev->convert_ctx, srcmem, dst->mem, bytesused, src->strides[0]);
	if (dst->dma_buf)
		sdmabuf_sync(dst->dma_buf, 0);
	if (src->dma_buf)
		sdmabuf_sync(src->dma_buf, 0);
	return bytesused;
}

EXT_API void *spassthrough_create(const char *devicename, device_type_e type, Passthrough_config_t *config)
{
	Passthrough_t *dev = calloc(1, sizeof(*dev));
	dev->completion_fd = -1;
	dev->resize.numerator = 1;
	dev->resize.denominator = 1;
	dev->nsplits = 1;
	dev->config = config;
	dev->name = devicename;
	dev->type = type;
	dev->controls = fastcontrols_create(_spassthroughdir, config->parent.name, sizeof(*dev->controls));
	warn("spassthrough: create %s", config->parent.name);
	if (type == device_control)
		return dev;
	if (dev->controls == NULL)
	{
		fastclean(_spassthroughdir, config->parent.name);
		dev->controls = fastcontrols_create(_spassthroughdir, config->parent.name, sizeof(*dev->controls));
	}
	if (dev->controls)
		dev->controls->state = 0;
	else
		err("spassthrough: controls disabled");
	dev->setflags = g_passthrough_setflags;
	if (config && config->convert)
	{

		if (config->convert->fourcc_in && config->convert->fourcc_in != config->parent.fourcc)
			err("spassthrough: convertion bad %.4s format", (char *)&config->parent.fourcc);
		else
		{
			dev->convert_ctx = config->convert->ops.create(config);
			if (dev->convert_ctx)
			{
				dev->copy = config->convert->ops.convert;
				config->mode |= (config->convert->copy)?MODE_COPY:0;
				config->mode |= (config->convert->master)?MODE_MASTER:0;
			}
			else
				err("spassthrough: %s convert create failed", config->parent.name);
		}
	}
	dev->size = dev->config->parent.stride * dev->config->parent.height;
	if (!dev->size)
	{
		dev->size = dev->config->parent.width * dev->config->parent.height * sizeof(uint32_t);
		dev->config->parent.fourcc = FOURCC_AB24;
	}
	return dev;
}

EXT_API void *spassthrough_duplicate(Passthrough_t *dev, Passthrough_config_t **pconfig)
{
	Passthrough_config_t *config = *pconfig;
	if (dev->type == device_input)
	{
		err("spassthrough: %s bad device type", (config)?config->parent.name:"");
		return NULL;
	}
	Passthrough_t *dup = calloc(1, sizeof(*dup));
	dup->completion_fd = -1;
	dev->type = device_output;
	dup->type = device_input;
	dup->resize.numerator = 1;
	dup->resize.denominator = 1;
	dup->dup = NULL;
	dup->parent = dev;
	dev->dup = dup;
	*pconfig = dup->config = malloc(sizeof(*dev->config));
	memmove(dup->config, config, sizeof(*dev->config));
	memset(&dup->config->parent, 0, sizeof(dup->config->parent));
	sconfig_mergedefinition(&dup->config->parent, &config->transfer);
	sconfig_mergedefinition(&dup->config->parent, &config->parent);
	dup->nsplits = config->parent.height / dup->config->parent.height;
	if (dev->convert_ctx)
	{
		if (config->convert->fourcc_out != 0)
			dup->config->parent.fourcc = config->convert->fourcc_out;
		if (config->convert->resize.numerator)
			dev->resize.numerator = config->convert->resize.numerator;
		if (config->convert->resize.denominator)
			dev->resize.denominator = config->convert->resize.denominator;
		dup->config->parent.stride *= dev->resize.numerator;
		dup->config->parent.stride /= dev->resize.denominator;
	}
	if ((dup->config->mode & MODE_COPY) && dup->nsplits > 1 && !(dup->config->mode & MODE_MASTER))
	{
		warn("spassthrough: %s split copy, master mode forced", config->parent.name);
		dup->config->mode |= MODE_MASTER;
	}
	dev->config->mode &= ~MODE_COPY;
	dev->config->mode &= ~MODE_MASTER;
	if (dev->config->branch.type != 0)
	{
		const FastVideoDevice_ops_t *opss[] = {
			&sfile_ops,
			NULL,
		};
		for (int i = 0; opss[i] != NULL; i++)
		{
			if (! strcmp(dev->config->branch.type, opss[i]->name))
				dev->branch.ops = opss[i];
		}
		DeviceConf_t *devconfig = NULL;
		if (dev->branch.ops)
			devconfig = dev->branch.ops->createconfig("");
		if (devconfig)
		{
			devconfig->name = dev->config->branch.name;
			devconfig->type = dev->config->branch.type;
			devconfig->entry = dev->config->branch.entry;
			if (devconfig->ops.loadconfiguration)
				devconfig->ops.loadconfiguration(devconfig, devconfig->entry);
			dev->branch.config = devconfig;
			dev->branch.dev = dev->branch.ops->create(devconfig->name, device_output, dev->branch.config);
		}
	}
	return dup;
}

EXT_API int spassthrough_loadsettings(Passthrough_t *dev, void *configentry)
{
#ifdef HAVE_JANSSON
	return spassthrough_loadjsonsettings(dev, configentry);
#else
	return 0;
#endif
}

static int _passthrough_createbuffers(Passthrough_t *dev, int nmems, void **mems, int *dmabufs, off_t *offsets, size_t size, int copy)
{
	int ret = 0;
	dev->nbuffers = nmems * dev->nsplits;
	dev->buffers = calloc(dev->nbuffers, sizeof(*dev->buffers));
	dev->size = size / dev->nsplits;
	int nsplits = dev->nsplits;
	void **tmems = NULL;
	int *tdmabufs = NULL;
	off_t *toffsets = NULL;
	if (copy || nsplits > 1)
	{
		if (mems)
			tmems = calloc(dev->nbuffers, sizeof(*mems));
		if (dmabufs)
			tdmabufs = calloc(dev->nbuffers, sizeof(*dmabufs));
		toffsets = calloc(dev->nbuffers, sizeof(*offsets));
	}
	for (int i = 0; i < dev->nbuffers; i++)
	{
		int spliter = (i % nsplits) ;
		Passthrought_Buffer_t *pbuf = calloc(1, sizeof(*pbuf));
		if (copy && (dev->config->mode & MODE_MASTER))
		{
			if (dmabufs &&
				(tdmabufs[i] = sdmabuf_create(spassthrough, dev->size)) > 0)
			{
				pbuf->mode |= BUFFER_CREATED;
				dmabufs = tdmabufs;
			}
			else if (mems && (tmems[i] = malloc(dev->size)) != NULL)
			{
				mems = tmems;
				pbuf->mode |= BUFFER_ALLOCATED;
			}
			else
			{
				err("spassthrough: buffer allocation error %m");
				ret = -1;
				copy = 0;
				if (tdmabufs)
					free(tdmabufs);
				tdmabufs = NULL;
				if (tmems)
					free(tmems);
				tmems = NULL;
				free(toffsets);
				toffsets = NULL;
				size = 0;
			}
			offsets = toffsets;
			/// for a copy we use the new buffers
			nsplits = 1;
		}
		dev->buffers[i].id = i;
		dev->buffers[i].size = dev->size;
		dev->buffers[i].map_offset = spliter * dev->size;
		if (offsets)
			dev->buffers[i].map_offset += offsets[i / nsplits];

		if (dmabufs)
		{
			dev->buffers[i].dma_buf = dmabufs[i / nsplits];
			if (!spliter)
				dev->buffers[i].mem = sdmabuf_map(dev->buffers[i].dma_buf, dev->buffers[i].size * nsplits, copy);
			else
				dev->buffers[i].mem = dev->buffers[i - spliter].mem;
			if (!spliter && dev->buffers[i].mem != SDMABUF_FAILED)
			{
				dev->buffers[i].map_size = dev->buffers[i].size * nsplits;
			}
			else if (dev->buffers[i].mem == SDMABUF_FAILED)
			{
				if (pbuf->mode & BUFFER_CREATED)
					sdmabuf_destroy(dev->buffers[i].dma_buf);
				err("spassthrough: impossible to map the input buffer %m");
				return -1;
			}
		}
		else if (mems)
			dev->buffers[i].mem = mems[i / nsplits];
		dev->buffers[i].private = pbuf;

		/// spassthrough doesn't manage multiplanar buffer
		if (dev->config->parent.stride)
			dev->buffers[i].strides[0] = dev->config->parent.stride;
		else if (dev->config->parent.height)
			dev->buffers[i].strides[0] = dev->size / dev->config->parent.height;
		else
			dev->buffers[i].strides[0] = dev->size;
		if (tdmabufs)
			tdmabufs[i] = dev->buffers[i].dma_buf;
		if (tmems)
			tmems[i] = dev->buffers[i].mem;
		if (toffsets)
			toffsets[i] = dev->buffers[i].map_offset;
	}
	if (!ret)
	{
		dbg("spassthrough: %d %s buffers allocation %s", dev->nbuffers, (dmabufs)?"dma":"mem", copy?"with copy":"");
	}
	dev->mems = mems;
	dev->dmabufs = dmabufs;
	dev->offsets = offsets;
	if (tmems)
		dev->mems = tmems;
	if (tdmabufs)
		dev->dmabufs = tdmabufs;
	if (toffsets)
		dev->offsets = toffsets;
	return ret;
}

static void _passthrough_releasebuffer(Passthrough_t *dev, int i)
{
	FrameBuffer_t *buffer = &dev->buffers[i];
	Passthrought_Buffer_t *pbuf = buffer->private;
	if (!pbuf)
		return;
	if (buffer->map_size)
		sdmabuf_unmap(buffer->mem, buffer->map_size);
	if (pbuf->mode & BUFFER_ALLOCATED)
		  free(buffer->mem);
	if (pbuf->mode & BUFFER_CREATED)
		sdmabuf_destroy(buffer->dma_buf);
	free(pbuf);
	buffer->mem = NULL;
}


static void _passthrough_freebuffers(Passthrough_t *dev)
{
	if (!dev->buffers)
		return;
	for (int i = 0; i < dev->nbuffers; i++)
	{
		_passthrough_releasebuffer(dev, i);
	}
	free(dev->buffers);
	dev->buffers = NULL;
	dev->nbuffers = 0;
}

EXT_API int spassthrough_requestbuffer(Passthrough_t *dev, enum buf_type_e t, ...)
{
	int ret = -1;
	Passthrough_config_t *config = dev->config;
	va_list ap;
	va_start(ap, t);
	switch (t)
	{
		case buf_type_memory:
		{
			int ntargets = va_arg(ap, int);
			void **targets = va_arg(ap, void **);
			size_t size = va_arg(ap, size_t);
			off_t *offsets = va_arg(ap, off_t *);
			int copymaster = (config->mode & (MODE_COPY | MODE_MASTER));
			if ((copymaster != MODE_COPY) && dev->parent)
				break;
			if (dev->buffers == NULL &&
				_passthrough_createbuffers(dev, ntargets, targets, NULL, offsets, size, copymaster))
			{
				_passthrough_freebuffers(dev);
				break;
			}
			ret = 0;
			size *= dev->resize.numerator;
			size /= dev->resize.denominator;
			if (dev->type == device_input && dev->branch.dev)
			{
				dev->branch.ops->destroy(dev->branch.dev);
				dev->branch.dev = NULL;
			}
		}
		break;
		case (buf_type_memory_master):
		{
			if (!dev->parent)
				config->mode |= MODE_MASTER;
			int copymaster = (config->mode & (MODE_COPY | MODE_MASTER));
			if ((copymaster == MODE_COPY) && dev->parent)
				break;
			if (!dev->buffers || !dev->mems)
			{
				if (dev->parent)
				{
					Passthrough_t *parent = dev->parent;
					ret = _passthrough_createbuffers(dev, parent->nbuffers, parent->mems,
						parent->dmabufs, parent->offsets, parent->size, config->mode & MODE_COPY);
				}
				else
				{
					void *mems[4] = {0};
					ret = _passthrough_createbuffers(dev, 4, mems, NULL, NULL, dev->size, 1);
				}
				if (ret)
					_passthrough_freebuffers(dev);
			}
			if (!dev->buffers || !dev->mems)
				break;
			int *ntargets = va_arg(ap, int *);
			void ***targets = va_arg(ap, void ***);
			size_t *size = va_arg(ap, size_t *);
			off_t **offsets = va_arg(ap, off_t **);
			if (ntargets != NULL)
				*ntargets = dev->nbuffers;
			if (targets != NULL)
			{
				*targets = dev->mems;
			}
			if (offsets != NULL)
				*offsets = dev->offsets;
			if (size != NULL)
				*size = dev->size;
			ret = 0;
			if (dev->type != device_input && dev->branch.dev)
			{
				dev->branch.ops->requestbuffer(dev->branch.dev, buf_type_memory, dev->nbuffers, dev->mems, dev->size, dev->offsets, NULL);
			}
		}
		break;
		case buf_type_dmabuf:
		{
			int ntargets = va_arg(ap, int);
			int *targets = va_arg(ap, int *);
			size_t size = va_arg(ap, size_t);
			off_t *offsets = va_arg(ap, off_t *);
			int copymaster = (config->mode & (MODE_COPY | MODE_MASTER));
			if ((copymaster != MODE_COPY) && dev->parent)
				break;
			if (dev->buffers == NULL &&
				_passthrough_createbuffers(dev, ntargets, NULL, targets, offsets, size, copymaster))
			{
				err("spassthrough: impossible to map the input buffer");
				_passthrough_freebuffers(dev);
				break;
			}
			ret = 0;
			/// prepare buffers for output stream.
			size *= dev->resize.numerator;
			size /= dev->resize.denominator;
			if (dev->type == device_input && dev->branch.dev)
			{
				dev->branch.ops->destroy(dev->branch.dev);
				dev->branch.dev = NULL;
			}
		}
		break;
		case buf_type_dmabuf_master:
		{
			if (!dev->parent)
				config->mode |= MODE_MASTER;
			int copymaster = (config->mode & (MODE_COPY | MODE_MASTER));
			if ((copymaster == MODE_COPY) && dev->parent)
				break;
			if (!dev->buffers || !dev->dmabufs)
			{
				if (dev->parent)
				{
					Passthrough_t *parent = dev->parent;
					ret = _passthrough_createbuffers(dev, parent->nbuffers, parent->mems,
						parent->dmabufs, parent->offsets, parent->size, config->mode & MODE_COPY);
				}
				else
				{
					int dmabufs[4] = {0};
					ret = _passthrough_createbuffers(dev, 4, NULL, dmabufs, NULL, dev->size, 1);
				}
				if (ret)
					_passthrough_freebuffers(dev);
			}
			if (!dev->buffers || !dev->dmabufs)
				break;
			int *ntargets = va_arg(ap, int *);
			int **targets = va_arg(ap, int **);
			size_t *size = va_arg(ap, size_t *);
			off_t **offsets = va_arg(ap, off_t **);
			if (ntargets != NULL)
				*ntargets = dev->nbuffers;
			if (targets != NULL)
			{
				*targets = dev->dmabufs;
			}
			if (offsets != NULL)
				*offsets = dev->offsets;
			if (size != NULL)
				*size = dev->size;
			ret = 0;
			if (dev->type != device_input && dev->branch.dev)
			{
				dev->branch.ops->requestbuffer(dev->branch.dev, buf_type_dmabuf, dev->nbuffers, dev->dmabufs, dev->size, dev->offsets, NULL);
			}
		}
		break;
		default:
			err("spassthrough: unkonwn buffer type");
	}
	va_end(ap);
	return ret;
}

EXT_API int spassthrough_fd(Passthrough_t *dev, int writer)
{
	if (writer != 1)
		return dev->completion_fd;
	return -1;
}

EXT_API int spassthrough_start(Passthrough_t *dev)
{
	if (dev->completion_fd < 0)
	{
		dev->completion_fd = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
		if (dev->completion_fd < 0)
		{
			err("spassthrough: %s eventfd creation failed %m, falling back to unconditional polling",
				dev->config->parent.name);
			return -1;
		}
	}
	for (int i = 0; i < dev->nbuffers; i++)
	{
		if (dev->type == device_input)
			dev->buffers[i].state = queued;
		else
			dev->buffers[i].state = dequeued;
	}
	if (dev->type == device_input)
		dev->curbuffer = NULL;
	dev->published = NULL;
	dev->waiting = 0;
	if (dev->copy && dev->dup->buffers[0].size == 0)
	{
		/// disable copy mode on buffer allocation error
		err("spassthrough: copy disabling");
		dev->config->mode &= ~MODE_COPY;
		dev->copy = NULL;
	}
	if (dev->type == device_input && dev->branch.dev)
	{
		dev->branch.ops->start(dev->branch.dev);
	}
	return 0;
}

EXT_API int spassthrough_stop(Passthrough_t *dev)
{
	if (dev->type == device_input && dev->branch.dev)
	{
		dev->branch.ops->stop(dev->branch.dev);
	}
	return 0;
}

static int _passthrough_wait(Passthrough_t *dev, FrameBuffer_t *buffer)
{
	spassthrough_dbg("spassthrough: buffer %d waits for its parts", buffer->id);
	if (dev->completion_fd >= 0)
	{
		uint64_t val;
		while (read(dev->completion_fd, &val, sizeof(val)) == sizeof(val));
		dev->waiting = 1;
	}
	errno = EAGAIN;
	return -1;
}

static int _passthrough_partsqueued(Passthrough_t *dup, int id)
{
	for (int j = 0; j < dup->nsplits; j++)
	{
		if (dup->buffers[id * dup->nsplits + j].state != queued)
			return 0;
	}
	return 1;
}

static void _passthrough_wakeup(Passthrough_t *dev)
{
	if (!dev->waiting || dev->curbuffer == NULL ||
		!_passthrough_partsqueued(dev->dup, dev->curbuffer->id))
		return;
	dev->waiting = 0;
	uint64_t n = 0;
	for (FrameBuffer_t *buffer = dev->curbuffer; buffer; buffer = buffer->next)
		n++;
	if (dev->completion_fd >= 0)
		(void)write(dev->completion_fd, &n, sizeof(n));
}

EXT_API int spassthrough_dequeue_input(Passthrough_t *dev, void **mem, size_t *bytesused, int *flags)
{
	FrameBuffer_t *buffer = dev->curbuffer;
	if (buffer == NULL || buffer->state != ready)
	{
		if (buffer) {spassthrough_dbg("spassthrough: dequeue input buffer %d not ready", buffer->id);}
		errno = EAGAIN;
		return -1;
	}
	spassthrough_dbg("spassthrough: dequeue input buffer %d", buffer->id);
#ifdef SPASSTHROUGH_ASYNCHRO
	dev->curbuffer = buffer->next;
	buffer->next = NULL;
#endif

	if (bytesused)
		*bytesused = (buffer->bytesused * dev->resize.numerator) / dev->resize.denominator;
	if (mem)
		*mem = (char *)buffer->mem + buffer->map_offset;
	if (flags)
		*flags = buffer->flags;
	buffer->state = dequeued;
	if (dev->completion_fd >= 0)
	{
		uint64_t val;
		(void)read(dev->completion_fd, &val, sizeof(val));
	}
	return buffer->id;
}

EXT_API int spassthrough_queue_input(Passthrough_t *dev, int index, void *mem, size_t bytesused, int flags)
{
	FrameBuffer_t *buffer = &dev->buffers[index];
	if (buffer->state != dequeued)
	{
		spassthrough_dbg("spassthrough: queue input buffer %d not dequeued", buffer->id);
		errno = EAGAIN;
		return -1;
	}
#ifndef SPASSTHROUGH_ASYNCHRO
	if (buffer != dev->curbuffer)
	{
		err("spassthrough: queue input buffer %d is not the fifo head", buffer->id);
		errno = EINVAL;
		return -1;
	}
	dev->curbuffer = buffer->next;
	buffer->next = NULL;
#endif
	buffer->state = queued;
	spassthrough_dbg("spassthrough:   queue input buffer %d", buffer->id);
	if (dev->parent)
		_passthrough_wakeup(dev->parent);
	return 0;
}

static int _passthrough_setflags(Passthrough_t *dev, FrameBuffer_t *buffer, int j)
{
	return buffer->flags;
}

int spassthrough_nsplits(Passthrough_t *dev)
{
	if (dev->dup)
		return dev->dup->nsplits;
	return dev->nsplits;
}

static int _passthrough_publish(Passthrough_t *dev, FrameBuffer_t *buffer)
{
	Passthrough_t *dup = dev->dup;
	int nsplits = dup->nsplits;
	if ((buffer->id + 1) * nsplits > dup->nbuffers)
	{
		err("spassthrough: buffers bad configuration");
		return -1;
	}
	for (int j = 0; j < nsplits; j++)
	{
		if (dup->buffers[buffer->id * nsplits + j].state != queued)
		{
			spassthrough_dbg("spassthrough: part %d of buffer %d not queued", j, buffer->id);
			errno = EAGAIN;
			return -1;
		}
	}
	size_t partsize = buffer->bytesused / nsplits;
	uint64_t n = 0;
	for (int j = 0; j < nsplits; j++)
	{
		FrameBuffer_t *part = &dup->buffers[buffer->id * nsplits + j];
		if (dev->copy)
		{
			FrameBuffer_t src = *buffer;
			if (src.mem)
				src.mem = (char *)buffer->mem + j * partsize;
			ssize_t ret = _passthrough_copy(dev, &src, part, partsize);
			if (ret < 0)
			{
				err("spassthrough: copy of buffer %d part %d error", buffer->id, j);
				continue;
			}
			part->bytesused = ret;
		}
		else
		{
			if (buffer->mem && !(buffer->map_size))
				part->mem = buffer->mem;
			part->dma_buf = buffer->dma_buf;
			part->bytesused = partsize;
		}
		part->flags = dev->setflags(dev, buffer, j);
		part->state = ready;

		part->next = NULL;
		if (dup->curbuffer == NULL)
			dup->curbuffer = part;
		else
		{
			FrameBuffer_t *last = dup->curbuffer;
			while (last->next) last = last->next;
			last->next = part;
		}
		n++;
	}
	if (n > 0)
		(void)write(dup->completion_fd, &n, sizeof(n));
	return 0;
}

EXT_API int spassthrough_dequeue_output(Passthrough_t *dev, void **mem, size_t *bytesused, int *flags)
{
	int state = dev->state;
	FrameBuffer_t *buffer = dev->curbuffer;
	if (buffer == NULL || buffer->state != ready)
	{
		if (buffer) {spassthrough_dbg("spassthrough: dequeue output buffer %d %s missmatch", buffer->id, (buffer->state == queued)?"queued": "dequeued");}
		errno = EAGAIN;
		return -1;
	}
	if (dev->dup && (!(state & MODE_DRYRUN) || dev->published == buffer))
	{
		if (dev->published != buffer)
		{
			/// the parts of the previous use of this buffer are still read
			if (!_passthrough_partsqueued(dev->dup, buffer->id))
				return _passthrough_wait(dev, buffer);
			if (_passthrough_publish(dev, buffer) < 0)
				return -1;
			dev->published = buffer;
		}
		/// without copy dequeue must wait all parts sending
		if (!dev->copy && !_passthrough_partsqueued(dev->dup, buffer->id))
			return _passthrough_wait(dev, buffer);
		dev->published = NULL;
	}
	spassthrough_dbg("spassthrough: dequeue output buffer %d", buffer->id);
	if (dev->branch.dev && dev->state & MODE_TEE)
	{
		dev->branch.ops->dequeue(dev->branch.dev, mem, bytesused, NULL);
	}
	if (dev->state & MODE_SHOOTING)
	{
		warn("spassthrough: shoot off %p", dev->dup);
		dev->state |= MODE_DRYRUN;
		dev->state &= ~MODE_SHOOTING;
	}
	if (bytesused)
		*bytesused = (buffer->bytesused * dev->resize.numerator) / dev->resize.denominator;
	if (mem)
		*mem = buffer->mem;
	if (flags)
		*flags = buffer->flags;
	dev->curbuffer = dev->curbuffer->next;
	buffer->state = dequeued;
	uint64_t val;
	(void)read(dev->completion_fd, &val, sizeof(val));
	return buffer->id;
}

EXT_API int spassthrough_queue_output(Passthrough_t *dev, int index, void *mem, size_t bytesused, int flags)
{
	if (dev->controls && dev->controls->state)
	{
		dev->state |= dev->controls->state;
		dev->controls->state = 0;
	}
	if (dev->controls && dev->controls->periodic > 0 )
	{
		dev->periodic++;
		if (dev->periodic == dev->controls->periodic)
		{
			dev->periodic = 0;
			dev->state |= MODE_SHOOT;
		}
	}
	if (dev->dup && (dev->state & MODE_SHOOT))
	{
		warn("spassthrough: shoot on %p", dev->dup);
		dev->state &= ~MODE_DRYRUN;
		dev->state &= ~MODE_SHOOT;
		dev->state |= MODE_SHOOTING;
	}
	if (dev->branch.dev && dev->state & MODE_TEE)
	{
		dev->branch.ops->queue(dev->branch.dev, index, mem, bytesused, 0);
	}
	FrameBuffer_t *buffer = &dev->buffers[index];
	if (buffer->state != dequeued)
	{
		spassthrough_dbg("spassthrough:   queue %s buffer %d %s missmatch", (dev->type != device_input)?"output":"input", buffer->id, (buffer->state == ready)?"always ready":"already queued");
		errno = EAGAIN;
		return -1;
	}
	buffer->state = queued;
	spassthrough_dbg("spassthrough:   queue output buffer %d", buffer->id);
	if (mem && !(buffer->map_size))
		buffer->mem = mem;
	if (bytesused == 0)
		bytesused = buffer->size;
	buffer->bytesused = bytesused;
	buffer->flags = flags;
	buffer->state = ready;
	buffer->next = NULL;
	if (dev->curbuffer == NULL)
		dev->curbuffer = buffer;
	else
	{
		FrameBuffer_t *curbuffer = dev->curbuffer;
		while (curbuffer->next) curbuffer = curbuffer->next;
		curbuffer->next = buffer;
	}
	if (!dev->waiting)
	{
		uint64_t one = 1;
		(void)write(dev->completion_fd, &one, sizeof(one));
	}
	return 0;
}

EXT_API int spassthrough_dequeue(Passthrough_t *dev, void **mem, size_t *bytesused, int *flags)
{
	if (dev->type == device_input)
		return spassthrough_dequeue_input(dev, mem, bytesused, flags);
	return spassthrough_dequeue_output(dev, mem, bytesused, flags);
}

EXT_API int spassthrough_queue(Passthrough_t *dev, int index, void *mem, size_t bytesused, int flags)
{
	if (index < 0 || index >= dev->nbuffers)
	{
		err("spassthrough: unkown %d buffer index to queue", index);
		return -1;
	}
	if (dev->type == device_input)
		return spassthrough_queue_input(dev,index, mem, bytesused, flags);
	return spassthrough_queue_output(dev,index, mem, bytesused, flags);
}

EXT_API void spassthrough_destroy(Passthrough_t *dev)
{
	if (dev->completion_fd >= 0)
		close(dev->completion_fd);
	if (dev->type == device_input && dev->branch.dev)
	{
		dev->branch.ops->destroy(dev->branch.dev);
	}
	_passthrough_freebuffers(dev);
	if (dev->config)
	{
		if (dev->config->convert && dev->convert_ctx)
			dev->config->convert->ops.destroy(dev->convert_ctx);
		if (dev->config->libraryhdl)
			dlclose(dev->config->libraryhdl);
		free(dev->config);
	}
#if 0
	/**
	 * currently this member may contain local buffers info or the pipe client
	 * buffers information
	 */
	if (dev->mems)
		free(dev->mems);
	if (dev->dmabufs)
		free(dev->dmabufs);
#endif
	if (dev->controls)
		fastcontrols_destroy(dev->controls);
	free(dev);
}

#ifdef HAVE_JANSSON
static int _passthrough_loadstate(Passthrough_t *dev, json_t *jconfig)
{
	if (json_is_object(jconfig))
	{
		json_t *jdryrun = json_object_get(jconfig, "dryrun");
		if (jdryrun && json_is_true(jdryrun))
			dev->controls->state |= MODE_DRYRUN;
		else if (jdryrun)
			dev->controls->state &= ~MODE_DRYRUN;
		json_t *jshoot = json_object_get(jconfig, "shoot");
		if (jshoot && json_is_true(jshoot))
			dev->controls->state |= MODE_SHOOT;
		else if (jshoot)
			dev->controls->state &= ~MODE_SHOOT;
		json_t *jtee = json_object_get(jconfig, "tee");
		if (jtee && json_is_true(jtee))
			dev->controls->state |= MODE_TEE;
		else if (jtee)
			dev->controls->state &= ~MODE_TEE;
		json_t *jperiodic = json_object_get(jconfig, "periodic");
		if (jperiodic && json_is_integer(jperiodic))
			dev->controls->periodic = json_integer_value(jperiodic);
	}
	if (json_is_string(jconfig))
	{
		const char *value = json_string_value(jconfig);
		if (!strcmp(value, "dryrun"))
			dev->controls->state |= MODE_DRYRUN;
		else if (!strcmp(value, "shoot"))
			dev->controls->state |= MODE_SHOOT;
		else if (!strcmp(value, "tee"))
			dev->controls->state |= MODE_TEE;
	}
	dev->state = dev->controls->state;
	return 0;
}

static int spassthrough_loadjsonsettings(Passthrough_t *dev, void *entry)
{
	json_t *jconfig = entry;
	if (dev->controls == NULL)
		return 0;
	json_t *jcontrols = json_object_get(jconfig,"controls");
	if (jcontrols && (json_is_array(jcontrols) || json_is_object(jcontrols)))
	{
		jconfig = jcontrols;
	}
	if (json_is_array(jconfig))
	{
		int index;
		json_t *jentry;
		json_array_foreach(jconfig, index, jentry)
		{
			_passthrough_loadstate(dev, jentry);
		}
	}
	else
		_passthrough_loadstate(dev, jconfig);

	return 0;
}

EXT_API int spassthrough_loadjsonconfiguration(void *arg, void *entry)
{
	json_t *jconfig = entry;

	Passthrough_config_t *config = (Passthrough_config_t *)arg;
	json_t *definition = json_object_get(jconfig, "definition");
	sconfig_loaddefinition(&config->parent, definition);

	json_t *transfer = json_object_get(jconfig, "transfer");
	sconfig_loaddefinition(&config->transfer, transfer);
	if (config->transfer.width == 0)
		config->transfer.width = config->parent.width;
	if (config->transfer.height == 0)
		config->transfer.height = config->parent.height;
	if (config->transfer.fourcc == 0)
		config->transfer.fourcc = config->parent.fourcc;
	if (config->transfer.modifiers == 0)
		config->transfer.modifiers = config->parent.modifiers;

	json_t *branch = json_object_get(jconfig, "branch");
	config->branch.entry = branch;
	if (branch && json_is_object(branch))
	{
		json_t *name = json_object_get(branch, "name");
		config->branch.name = json_string_value(name);
		json_t *type = json_object_get(branch, "type");
		config->branch.type = json_string_value(type);
	}

	json_t *jmaster = json_object_get(jconfig, "master");
	if (jmaster && json_is_true(jmaster))
		config->mode |= MODE_MASTER;

	const char *convert = NULL;
	json_t *jcopy = json_object_get(jconfig, "copy");
	if ((jcopy && json_is_true(jcopy)) || (config->mode & MODE_COPY))
		convert = sconvert_passthrough.name;

	json_t *jconvert = json_object_get(jconfig, "convert");
	if (jconvert && json_is_object(jconvert))
	{
		json_t *library = json_object_get(jconvert, "library");
		if (library && json_is_string(library))
		{
			config->libraryhdl = dlopen(json_string_value(library), RTLD_NOW);
			json_decref(library);
		}
		jconvert = json_object_get(jconvert, "name");
	}
	if (jconvert && json_is_string(jconvert))
	{
		convert = json_string_value(jconvert);
	}
	if (convert)
	{
		for (Convert_t *plugin = spassthrough_convert_next(NULL);
			plugin != NULL; plugin = spassthrough_convert_next(plugin))
		{
			if (! strcmp(convert, plugin->name))
			{
				config->convert = plugin;
				if (!config->transfer.fourcc)
					config->transfer.fourcc = plugin->fourcc_out;
				if (plugin->copy)
					config->mode |= MODE_COPY;
				warn("spassthrough: convertion %s found", convert);
				break;
			}
		}
		if (config->convert == NULL)
			err("spassthrough: convertion %s not found", convert);
	}

	return 0;
}

int spassthrough_capabilities(Passthrough_t *dev, json_t *capabilities, int all)
{
	json_t *names = json_array();
	json_array_append_new(names, json_string(dev->name));
	json_object_set_new(capabilities, "name", names);
	json_object_set_new(capabilities, "type", json_string(spassthrough_ops.name));
	json_t *dryrun = json_object();
	json_object_set_new(dryrun, "name", json_string("dryrun"));
	json_object_set_new(dryrun, "value", json_false());
	json_t *tee = json_object();
	json_object_set_new(tee, "name", json_string("tee"));
	json_object_set_new(tee, "value", json_false());
	json_t *controls = json_array();
	json_array_append_new(controls, dryrun);
	json_array_append_new(controls, tee);
	json_object_set_new(capabilities, "controls", controls);
	json_t *branch = json_object();
	json_object_set_new(branch, "name", json_string("enc-h264"));
	json_object_set_new(branch, "type", json_string("v4l2"));
	json_object_set_new(capabilities, "branch", branch);
	json_object_set_new(capabilities, "copy", json_false());
	json_t *convert = json_object();
	json_object_set_new(convert, "name", json_string("rgba"));
	json_object_set_new(convert, "library", json_string("/usr/lib/libsconvert_rgba.so"));
	json_object_set_new(capabilities, "convert", convert);
	return 0;
}

FastVideoDevice_ops_t spassthrough_ops = {
	.name = "passthrough",
	.createconfig = spassthrough_createconfig,
	.create = (FastVideoDevice_create_t)spassthrough_create,
	.duplicate = (FastVideoDevice_duplicate_t)spassthrough_duplicate,
	.loadsettings = (FastVideoDevice_loadsettings_t)spassthrough_loadsettings,
	.capabilities = (FastVideoDevice_capabilities_t)spassthrough_capabilities,
	.requestbuffer = (FastVideoDevice_requestbuffer_t)spassthrough_requestbuffer,
	.eventfd = (FastVideoDevice_eventfd_t)spassthrough_fd,
	.start = (FastVideoDevice_start_t)spassthrough_start,
	.stop = (FastVideoDevice_stop_t)spassthrough_stop,
	.dequeue = (FastVideoDevice_dequeue_t)spassthrough_dequeue,
	.queue = (FastVideoDevice_queue_t)spassthrough_queue,
	.destroy = (FastVideoDevice_destroy_t)spassthrough_destroy,
};

static void __attribute__ ((constructor)) spassthrough_init()
{
	fastvideodevice_ops_append_t _fastvideodevice_ops_append;
	void *hdl = dlopen(NULL, RTLD_NOW);
	_fastvideodevice_ops_append = dlsym(hdl, "fastvideodevice_ops_append");
	if (_fastvideodevice_ops_append)
	{
		_fastvideodevice_ops_append(&spassthrough_ops);
	}
}
#endif
