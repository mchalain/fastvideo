#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>

#ifdef HAVE_JANSSON
#include <jansson.h>
#endif

#include "sfile.h"
#include "sconfig.h"
#include "sdmabuf.h"
#include "log.h"

#define MAX_BUFFERS 4
#define MODE_MASTER 0x01

extern const Proto_t proto_file;

static const char str_p7[] = "P7";
static const char str_rgba[] = "RGB_ALPHA";
static const char str_rgb[] = "RGB";
static const char str_cmyk[] = "CMYK";
static const char str_grayscale[] = "GRAYSCALE";

struct File_s
{
	FileConfig_t *config;
	const char *path;
	void *ctx;
	const Proto_t *ops;
	uint32_t width;
	uint32_t height;
	uint32_t fourcc;
	device_type_e type;
	int mode;
	uint8_t	bpp;
	uint8_t nbuffers;
	FrameBuffer_t *buffers;
	FrameBuffer_t *fifo;
	char header[128];
	size_t headerlen;
	Convert_t *convert;
	void *convert_ctx;
	void *outmem;
	size_t outsize;
	uint32_t frames;
};

EXT_API int sfile_queue(File_t *dev, int index, void *mem, size_t bytesused, int flags);

static void _sfile_freebuffers(File_t *dev)
{
	if (dev->buffers == NULL)
		return;
	for (int i = 0; i < dev->nbuffers; i++)
	{
		FrameBuffer_t *buffer = &dev->buffers[i];
		if (buffer->dma_buf > 0 && buffer->mem && buffer->mem != SDMABUF_FAILED)
			sdmabuf_unmap((char *)buffer->mem - buffer->map_offset,
				buffer->map_offset + buffer->map_size);
		if ((dev->mode & MODE_MASTER) && buffer->dma_buf > 0)
			sdmabuf_destroy(buffer->dma_buf);
		else if ((dev->mode & MODE_MASTER))
			free(buffer->mem);
		dev->buffers[i].map_size = 0;
	}
	free(dev->buffers);
	dev->buffers = NULL;
	dev->nbuffers = 0;
	dev->mode &= ~MODE_MASTER;
}

static int _sfile_convert_init(File_t *dev, size_t outsize)
{
	dev->convert = dev->config->convert;
	if (!dev->convert)
		return 0;
	dev->convert_ctx = dev->convert->ops.create((Passthrough_config_t *)dev->config);
	if (!dev->convert_ctx)
	{
		err("sfile: %s convert '%s' rejected this device's configuration", dev->path, dev->convert->name);
		return -1;
	}
	dev->outsize = outsize;
	dev->outmem = calloc(1, dev->outsize);
	if (!dev->outmem)
	{
		err("sfile: %s convert scratch allocation error %m", dev->path);
		dev->convert->ops.destroy(dev->convert_ctx);
		dev->convert_ctx = NULL;
		return -1;
	}
	return 0;
}

EXT_API File_t * sfile_create(const char *filename, device_type_e type, FileConfig_t *config)
{
	if (type != device_input && type != device_output)
	{
		err("sfile: support only input or output devices");
		return NULL;
	}
	const Proto_t *ops = &proto_file;
	if (!config)
	{
		err("sfile: need a configuration");
		return NULL;
	}
	if (config && config->proto)
		ops = config->proto;
	if (config->parent.fps == (uint32_t)-1)
		config->parent.fps = 0;
	void *ctx = ops->create(&config->protoconf, &config->parent.definition);
	if (ctx == NULL)
		return NULL;

	File_t *dev = calloc(1, sizeof(*dev));
	dev->config = config;
	dev->ctx = ctx;
	dev->ops = ops;
	dev->type = type;
	dev->path = config->protoconf.host;
	dev->width = config->parent.width;
	dev->height = config->parent.height;
	dev->fourcc = config->parent.fourcc;
	dev->bpp = dev->width ? (config->parent.stride / dev->width) : 0;
	if (strstr(dev->path, ".pam") != NULL)
		config->header = File_PAM_e;
	if (type == device_output)
	{
		switch (config->header)
		{
			case File_PAM_e:
			{
				const char *P = str_p7;
				const char *format;
				if (dev->fourcc == FOURCC_XB24)
					format = str_rgba;
				if (dev->fourcc == FOURCC_RGB3)
					format = str_rgb;
				if (dev->fourcc == FOURCC_YUYV)
					format = str_cmyk;
				if (dev->fourcc == FOURCC_R8)
					format = str_grayscale;
				/// add TIFF header for other fourcc
				dev->headerlen = snprintf(dev->header, sizeof(dev->header),
					"%s\nWIDTH %.4d\nHEIGHT %.4d\nDEPTH %.1d\nMAXVAL 255\nTUPLTYPE %s\nENDHDR\n",
					P, dev->width, dev->height, dev->bpp, format);
			}
			break;
			default:
		}
		warn("sfile: %s opened for %ux%u %.4s", dev->path, dev->width, dev->height, (const char*)&dev->fourcc);
	}
	if (type == device_input)
	{
		ops->connect(dev->ctx);
		switch (config->header)
		{
			case File_PAM_e:
			{
				/// add TIFF header for other fourcc
				char format[16] = {0};
				int ret = ops->recv(dev->ctx, dev->header, sizeof(dev->header), 0);
				if (ret < sizeof(dev->header))
				{
					err("sfile: bad input file");
					free(dev);
					return NULL;
				}
				dev->headerlen = sscanf(dev->header,
					"P7 WIDTH %d HEIGHT %d DEPTH %hhd MAXVAL 255 TUPLTYPE %s ENDHDR",
					&dev->width, &dev->height, &dev->bpp, format);
				if (!strncasecmp(format, "RGB_ALPHA", 16))
					dev->fourcc = FOURCC_XB24;
				else if (!strncasecmp(format, "RGB", 16))
				{
					if (dev->bpp == 2)
						dev->fourcc = FOURCC_RG565;
					if (dev->bpp == 3)
						dev->fourcc = FOURCC_RGB3;
				}
				else if (!strncasecmp(format, "CMYK", 16))
				{
					if (dev->bpp == 2)
						dev->fourcc = FOURCC_YUYV;
				}
			}
			break;
			default:
		}
		config->parent.width = dev->width;
		config->parent.height = dev->height;
		config->parent.fourcc = dev->fourcc;
		config->parent.stride = dev->width * dev->bpp;

		warn("sfile: %s opened for %ux%u %.4s", dev->path, dev->width, dev->height, (const char*)&dev->fourcc);

		dev->buffers = calloc(MAX_BUFFERS, sizeof(FrameBuffer_t));
		size_t size = dev->width;
		size *= dev->height;
		size *= dev->bpp;
		size_t outsize = size;
		if (config->convert)
		{
			if (_sfile_convert_init(dev, size) < 0)
				return NULL;
			if (dev->convert->resize.denominator > 0)
			{
				outsize *= dev->convert->resize.numerator;
				outsize /= dev->convert->resize.denominator;
			}
		}
		dev->mode |= MODE_MASTER;
		for (int i = 0; i < MAX_BUFFERS; i++, dev->nbuffers++)
		{
			int dma_buf = sdmabuf_create("sfile", outsize);
			if (dma_buf < 0)
				dev->buffers[i].mem = calloc(1, outsize);
			else
			{
				dev->buffers[i].mem = sdmabuf_map(dma_buf, outsize, 1);
				dev->buffers[i].map_size = outsize;
			}
			if (!dev->buffers[i].mem || dev->buffers[i].mem == SDMABUF_FAILED)
			{
				err("sfile: buffer allocation error %m");
				break;
			}
			dev->buffers[i].dma_buf = dma_buf;
			dev->buffers[i].id = i;
			dev->buffers[i].size = outsize;
			dev->buffers[i].bpp = dev->bpp;
		}

	}

	return dev;
}

EXT_API int sfile_requestbuffer(File_t *dev, enum buf_type_e t, ...)
{
	int ret = 0;
	va_list ap;
	va_start(ap, t);
	switch (t)
	{
		case buf_type_memory:
		{
			int nmem = va_arg(ap, int);
			void **mems = va_arg(ap, void **);
			size_t size = va_arg(ap, size_t);
			off_t *offsets = va_arg(ap, off_t *);
			FrameBuffer_t *buffers = NULL;
			buffers = calloc(nmem, sizeof(FrameBuffer_t));
			for (int i = 0; i < nmem; i++)
			{
				buffers[i].map_offset = offsets ? offsets[i] : 0;
				buffers[i].mem = (char *)mems[i] + buffers[i].map_offset;
				buffers[i].size = size;
				if (i < (nmem - 1))
					buffers[i].next = &buffers[i + 1];
			}
			_sfile_freebuffers(dev);
			dev->buffers = buffers;
			dev->nbuffers = nmem;
			if (!dev->outmem && dev->config->convert)
			{
				size_t outsize = size;
				if (dev->config->convert->resize.denominator > 0)
				{
					outsize *= dev->config->convert->resize.numerator;
					outsize /= dev->config->convert->resize.denominator;
				}
				if (_sfile_convert_init(dev, outsize) < 0)
					ret = -1;
			}
		}
		break;
		case buf_type_memory_master:
		{
			if (!dev->buffers || dev->nbuffers == 0)
			{
				ret = -1;
				break;
			}
			int *ntargets = va_arg(ap, int *);
			void ***targets = va_arg(ap, void ***);
			size_t *size = va_arg(ap, size_t *);
			if (targets != NULL)
			{
				*targets = calloc(dev->nbuffers, sizeof(void*));
				for (int i = 0; i < dev->nbuffers; i++)
				{
					(*targets)[i] = dev->buffers[i].mem;
					dbg("sfile: memory[%d]: %p %zu", i, dev->buffers[i].mem, dev->buffers[i].size);
				}
			}
			if (ntargets != NULL)
				*ntargets = dev->nbuffers;
			if (size != NULL)
				*size = dev->buffers[0].size;
			ret = (dev->nbuffers == 0);
		}
		break;
		case buf_type_dmabuf:
		{
			int ntargets = va_arg(ap, int);
			int *targets = va_arg(ap, int *);
			size_t size = va_arg(ap, size_t);
			off_t *offsets = va_arg(ap, off_t *);
			FrameBuffer_t *buffers = NULL;
			buffers = calloc(ntargets, sizeof(FrameBuffer_t));
			int nmapped = 0;
			for (int i = 0; i < ntargets; i++, nmapped++)
			{
				buffers[i].dma_buf = targets[i];
				buffers[i].map_offset = offsets ? offsets[i] : 0;
				buffers[i].size = size;
				void *mapped = sdmabuf_map(targets[i], buffers[i].map_offset + size,
					dev->type == device_input);
				if (mapped == SDMABUF_FAILED)
				{
					err("sfile: impossible to map the buffer %d %m", i);
					ret = -1;
					break;
				}
				buffers[i].map_size = size;
				buffers[i].mem = (char *)mapped + buffers[i].map_offset;
				if (i < (ntargets - 1))
					buffers[i].next = &buffers[i + 1];
			}
			if (ret < 0)
			{
				for (int i = 0; i < nmapped; i++)
					sdmabuf_unmap((char *)buffers[i].mem - buffers[i].map_offset,
						buffers[i].map_offset + buffers[i].map_size);
				free(buffers);
				break;
			}
			_sfile_freebuffers(dev);
			dev->buffers = buffers;
			dev->nbuffers = ntargets;
			if (!dev->outmem && dev->config->convert)
			{
				size_t outsize = size;
				if (dev->config->convert->resize.denominator > 0)
				{
					outsize *= dev->config->convert->resize.numerator;
					outsize /= dev->config->convert->resize.denominator;
				}
				if (_sfile_convert_init(dev, outsize) < 0)
					ret = -1;
			}
		}
		break;
		case buf_type_dmabuf_master:
		{
			if (!dev->buffers || dev->nbuffers == 0 || dev->buffers[0].dma_buf == -1)
			{
				ret = -1;
				break;
			}
			int *ntargets = va_arg(ap, int *);
			int **targets = va_arg(ap, int **);
			size_t *size = va_arg(ap, size_t *);
			if (targets != NULL)
			{
				*targets = calloc(dev->nbuffers, sizeof(int));
				for (int i = 0; i < dev->nbuffers; i++)
				{
					(*targets)[i] = dev->buffers[i].dma_buf;
					dbg("sfile: memory[%d]: %d %zu", i, dev->buffers[i].dma_buf, dev->buffers[i].size);
				}
			}
			if (ntargets != NULL)
				*ntargets = dev->nbuffers;
			if (size != NULL)
				*size = dev->buffers[0].size;
			ret = (dev->nbuffers == 0);
		}
		break;
		default:
			err("sfile: support only without master");
			va_end(ap);
			return -1;
	}
	va_end(ap);
	return ret;
}

EXT_API int sfile_fd(File_t *dev, int writer)
{
#if 0
	return dev->ops->fd(dev->ctx);
#else
	if (!writer && dev->type == device_input)
	{
		int ret = -1;
		for (int i = 0; i < dev->nbuffers; i++)
		{
			if (dev->buffers[i].state == queued)
			{
				ret = dev->ops->fd(dev->ctx);
				break;
			}
		}
		return ret;
	}
	return -1;
#endif
}

EXT_API int sfile_start(File_t *dev)
{
	dev->fifo = NULL;
	int ret = dev->ops->connect(dev->ctx);
	if (ret < 0)
		return ret;
	if (dev->type == device_input)
	{
		dbg("sfile: start buffers enqueuing");
		for (int i = 0; i < dev->nbuffers; i++)
		{
			if (sfile_queue(dev, i, NULL, 0, 0))
				return -1;
		}
	}
	return 0;
}

EXT_API int sfile_stop(File_t *dev)
{
	dev->ops->close(dev->ctx);
	return 0;
}

EXT_API int sfile_dequeue(File_t *dev, void **mem, size_t *bytesused, int *flags)
{
	FrameBuffer_t *buffer = dev->fifo;
	if (buffer == NULL || buffer->state != queued)
	{
		errno = EAGAIN;
		return -1;
	}
	int ret = buffer - dev->buffers;
	int fps = (int)dev->config->parent.fps;
	if (dev->type == device_input && fps != 0)
	{
		useconds_t usec = -fps * 1000000;
		if (fps > 0)
			usec = 1000000 / fps;
		usleep(usec);
	}
		dev->frames++;
	if (dev->frames == dev->config->protoconf.maxframes)
	{
		dev->frames = 0;
		dev->ops->close(dev->ctx);
		dev->ops->connect(dev->ctx);
	}
	if (dev->frames == UINT32_MAX)
		dev->frames = 0;
	if (bytesused)
		*bytesused = buffer->bytesused;
	if (mem && buffer->mem)
		*mem = buffer->mem;
	if (flags)
		*flags = buffer->flags;
	dev->fifo = buffer->next;
	buffer->next = NULL;
	buffer->state = dequeued;
	return ret;
}

EXT_API int sfile_queue(File_t *dev, int index, void *mem, size_t bytesused, int flags)
{
	if (index < 0 || index >= dev->nbuffers)
	{
		err("sfile: unkown %d buffer index to queue", index);
		return -1;
	}
	FrameBuffer_t *buffer = &dev->buffers[index];
	if (buffer->state == queued)
	{
		/// already into the fifo: queuing it again would loop the list
		err("sfile: buffer %d already queued", index);
		errno = EAGAIN;
		return -1;
	}
	if (bytesused == 0)
		bytesused = buffer->size;
	if (bytesused > buffer->size)
	{
		warn("sfile: buffer too small %zu %zu", buffer->size, bytesused);
	}
	if (dev->type == device_output)
	{
		if (buffer->dma_buf > 0)
		{
			if (sdmabuf_sync(buffer->dma_buf, 1) < 0)
				warn("sfile: dmabuf sync start error %m");
			mem = buffer->mem;
		}
		if (mem == NULL)
			mem = buffer->mem;
		void *sendmem = mem;
		size_t sendlen = bytesused;
		if (dev->convert)
		{
			sendlen = dev->convert->ops.convert(dev->convert_ctx, mem, dev->outmem, bytesused, bytesused);
			sendmem = dev->outmem;
		}
		ssize_t ret = 0;
		if (dev->headerlen)
			ret = dev->ops->send(dev->ctx, dev->header, dev->headerlen, Proto_More);
		if (ret >= 0)
			ret = dev->ops->send(dev->ctx, sendmem, sendlen, 0);
		if (buffer->dma_buf > 0 && sdmabuf_sync(buffer->dma_buf, 0) < 0)
			warn("sfile: dmabuf sync end error %m");
		if (ret < 0)
		{
			err("sfile: write to file \"%s\" error: %m", dev->path);
			return -1;
		}
		buffer->bytesused = ret;
	}
	else if (dev->type == device_input)
	{
		void *mem = buffer->mem;
		void *readmem = dev->convert ? dev->outmem : mem;
		size_t readsize = dev->convert ? dev->outsize : bytesused;
		if (buffer->dma_buf > 0)
		{
			sdmabuf_sync(buffer->dma_buf, 1);
		}
		ssize_t ret = dev->ops->recv(dev->ctx, readmem, readsize, 0);
		if (ret > 0 && dev->convert)
		{
			ret = dev->convert->ops.convert(dev->convert_ctx, dev->outmem, mem, ret, ret);
		}
		if (buffer->dma_buf > 0)
			sdmabuf_sync(buffer->dma_buf, 0);
		if (ret <= 0)
		{
			err("sfile: read from file \"%s\" error: %m", dev->path);
			return -1;
		}
		buffer->bytesused = ret;
	}
	buffer->flags = flags;
	buffer->state = queued;
	buffer->next = NULL;
	if (dev->fifo == NULL)
		dev->fifo = buffer;
	else
	{
		FrameBuffer_t *last = dev->fifo;
		while (last->next) last = last->next;
		last->next = buffer;
	}
	return 0;
}

EXT_API void sfile_destroy(File_t *dev)
{
	dev->ops->destroy(dev->ctx);
	if (dev->convert && dev->convert_ctx)
		dev->convert->ops.destroy(dev->convert_ctx);
	if (dev->outmem)
		free(dev->outmem);
	_sfile_freebuffers(dev);
	sconfig_finalproto(&dev->config->protoconf);
	if (dev->config)
		free(dev->config);
	free(dev);
}

#ifdef HAVE_JANSSON

int sfile_loadjsonconfiguration(void *arg, void *entry)
{
	json_t *jconfig = entry;

	FileConfig_t *config = (FileConfig_t *)arg;
	json_t *definition = json_object_get(jconfig, "definition");
	if (definition)
		sconfig_loaddefinition(&config->parent, definition);
	json_t *modes = json_object_get(jconfig, "protocol");
	if (modes == NULL)
		modes = json_object_get(jconfig, "proto");
	if (config->protoconf.mode == NULL && modes && json_is_array(modes))
	{
		json_t *mode;
		int index;
		json_array_foreach(modes, index, mode)
		{
			if (mode && json_is_string(mode))
			{
				const char *value = json_string_value(mode);
				for (int i = 0; i < (sizeof(_protos)/sizeof(*_protos)); i++)
				{
					if (_protos[i] && !strcasecmp(value, _protos[i]->name))
					{
						config->proto = _protos[i];
						break;
					}
				}
			}
		}
	}
	if (modes && json_is_string(modes))
	{
		const char *value = json_string_value(modes);
		config->protoconf.mode = value;
		for (int i = 0; i < (sizeof(_protos)/sizeof(*_protos)); i++)
		{
			if (_protos[i] && !strcasecmp(value, _protos[i]->name))
			{
				config->proto = _protos[i];
				break;
			}
		}
	}
	sconfig_loadproto(&config->protoconf, jconfig);
	if (config->protoconf.mode && ! strncasecmp(config->protoconf.mode, "pam", 3))
		config->header = File_PAM_e;
	json_t *convert = json_object_get(jconfig, "convert");
	if (convert && json_is_object(convert))
		convert = json_object_get(convert, "name");
	if (convert && json_is_string(convert))
	{
		const char *value = json_string_value(convert);
		for (Convert_t *conv = spassthrough_convert_next(NULL); conv != NULL; conv = spassthrough_convert_next(conv))
		{
			if (conv->name && !strcmp(value, conv->name))
			{
				config->convert = conv;
				break;
			}
		}
	}
	return 0;
}
#else
int sfile_loadjsonconfiguration(void *arg, void *entry)
{
	FileConfig_t *config = (FileConfig_t *)arg;
	if (config->parent.name != NULL)
	{
		const char *filepath = strchr(config->parent.name, ':');
		if (filepath)
		{
			config->filename = filepath + 1;
		}
	}
	return 0;
}
#endif

DeviceConf_t * sfile_createconfig(const char *name)
{
	FileConfig_t *devconfig = NULL;

	devconfig = calloc(1, sizeof(FileConfig_t));
	devconfig->parent.fps = -1;
	sconfig_initproto(&devconfig->protoconf, name);
#ifdef HAVE_JANSSON
	devconfig->parent.ops.loadconfiguration = sfile_loadjsonconfiguration;
#endif
	const char *fps = sconfig_option(name, "fps");
	if (fps)
		devconfig->parent.fps = sconfig_intoption(fps);
	return (DeviceConf_t *)devconfig;
}

const FastVideoDevice_ops_t sfile_ops = {
	.name = "file",
	.createconfig = sfile_createconfig,
	.create = (FastVideoDevice_create_t)sfile_create,
	.duplicate = (FastVideoDevice_duplicate_t)NULL,
	.loadsettings = (FastVideoDevice_loadsettings_t)NULL,
	.requestbuffer = (FastVideoDevice_requestbuffer_t)sfile_requestbuffer,
	.eventfd = (FastVideoDevice_eventfd_t)sfile_fd,
	.start = (FastVideoDevice_start_t)sfile_start,
	.stop = (FastVideoDevice_stop_t)sfile_stop,
	.dequeue = (FastVideoDevice_dequeue_t)sfile_dequeue,
	.queue = (FastVideoDevice_queue_t)sfile_queue,
	.destroy = (FastVideoDevice_destroy_t)sfile_destroy,
};

#include <dlfcn.h>

static void __attribute__ ((constructor)) sfile_init()
{
	fastvideodevice_ops_append_t _fastvideodevice_ops_append;
	void *hdl = dlopen(NULL, RTLD_NOW);
	_fastvideodevice_ops_append = dlsym(hdl, "fastvideodevice_ops_append");
	if (_fastvideodevice_ops_append)
	{
		_fastvideodevice_ops_append(&sfile_ops);
	}
}
