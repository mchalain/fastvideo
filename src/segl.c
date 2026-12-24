#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <errno.h>
#include <inttypes.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "segl.h"
#include "log.h"
#include "sdmabuf.h"

#define TEST_TEXTURE_FORMAT 0

#define SEGL_NOPROGRAM 0x01

#define segl_dbg(...)

EXT_API int segl_start(EGL_t *dev);
EXT_API int segl_stop(EGL_t *dev);
EXT_API int segl_queue(EGL_t *dev, int id, void *mem, size_t bytesused, int flags);
EXT_API int segl_dequeue(EGL_t *dev, void **mem, size_t *bytesused, int *flags);

static const EGLNative_t *_segl_get_native(const char *name);
static const EGLExport_t *_segl_get_export(const char *name);

const EGLNative_t * _natives[5] = {0};

void segl_native_append(EGLNative_t *native)
{
	int i = 0;
	for (; _natives[i] && i < sizeof(_natives) / sizeof(*_natives); i++);
	if (i < sizeof(_natives)/sizeof(*_natives))
		_natives[i] = native;
}

const EGLExport_t * _exports[5] = {0};

void segl_export_append(EGLExport_t *export)
{
	int i = 0;
	for (; _exports[i] && i < sizeof(_exports) / sizeof(*_exports); i++);
	if (i < sizeof(_exports)/sizeof(*_exports))
		_exports[i] = export;
}

const EGLProg_ops_t *_prog_ops[5] = {0};

void segl_program_ops_append(EGLProg_ops_t *prog_ops)
{
	int i = 0;
	for (; _prog_ops[i] && i < sizeof(_prog_ops) / sizeof(*_prog_ops); i++);
	if (i < sizeof(_prog_ops)/sizeof(*_prog_ops))
		_prog_ops[i] = prog_ops;
}

typedef struct EGL_s EGL_t;
struct EGL_s
{
	EGLConfig_t *config;
	const EGLNative_t *native;
	device_type_e type;
	EGLDisplay egldisplay;
	EGLConfig eglconfig;
	EGLContext eglcontext;
	EGLSurface eglsurface;
	EGL_t *dup;
	const EGLExport_t *export;
	void *export_ctx;
	void* native_ctx;
	const EGLProg_ops_t *program_ops;
	GLProgram_t *programs;
	GLBuffer_t *buffers;
	void *arraybuffers;
	int nbuffers;
	GLBuffer_t *fifo;
	GLBuffer_t *fifoend;
	int nfifos;
	int fence;
#ifdef SEGL_INFLIGHT
	int depth;
	int ninflight;
#endif
};

#ifndef EGL_KHR_image
#error "this version of EGL doesn't support KHR Image"
#endif
#ifndef EGL_EGLEXT_PROTOTYPES
#if defined(EGL_KHR_image)
static PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR = NULL;
static PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR = NULL;
#endif
#if EGL_EXT_image_dma_buf_import_modifiers
static PFNEGLQUERYDMABUFFORMATSEXTPROC eglQueryDmaBufFormatsEXT = NULL;
static PFNEGLQUERYDMABUFMODIFIERSEXTPROC eglQueryDmaBufModifiersEXT = NULL;
#endif

static int _egl_initprototypes(void)
{
	eglCreateImageKHR = (void *) eglGetProcAddress("eglCreateImageKHR");
	if(eglCreateImageKHR == NULL)
	{
		return -1;
	}
	eglDestroyImageKHR = (void *) eglGetProcAddress("eglDestroyImageKHR");
	if(eglDestroyImageKHR == NULL)
	{
		return -1;
	}
	eglQueryDmaBufFormatsEXT = (void *) eglGetProcAddress("eglQueryDmaBufFormatsEXT");
	if(eglQueryDmaBufFormatsEXT == NULL)
	{
		return -1;
	}
	eglQueryDmaBufModifiersEXT = (void *) eglGetProcAddress("eglQueryDmaBufModifiersEXT");
	if(eglQueryDmaBufModifiersEXT == NULL)
	{
		return -1;
	}
	return 0;
}
#else
#define _egl_initprototypes(...)
#endif

int _egl_hasextension(EGLDisplay eglDisplay, const char *extension)
{
	const char *extensions = eglQueryString(eglDisplay, EGL_EXTENSIONS);
	return (strstr(extensions, extension) != NULL);
}

int segl_hasextension(EGL_t *dev, const char *extension)
{
	return _egl_hasextension(dev->egldisplay, extension);
}

#ifdef DEBUG
static int _egl_configinfo(EGLDisplay eglDisplay, EGLConfig eglConfig)
{
	if (eglConfig == EGL_NO_CONFIG_KHR)
		return -1;
	EGLint id;
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_CONFIG_ID, &id);
	EGLint redsize;
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_RED_SIZE, &redsize);
	EGLint greensize;
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_GREEN_SIZE, &greensize);
	EGLint bluesize;
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_BLUE_SIZE, &bluesize);
	EGLint alphasize;
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_ALPHA_SIZE, &alphasize);
	EGLint texturetype;
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_BIND_TO_TEXTURE_RGB, &texturetype);
	EGLint buffertype;
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_COLOR_BUFFER_TYPE, &buffertype);
	EGLint surfacetype;
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_SURFACE_TYPE, &surfacetype);
	segl_dbg("segl: config[%.2d]\t%s %d/%d/%d/%d %s", id, (surfacetype & EGL_PBUFFER_BIT)?"pbuffer":"window", redsize, greensize, bluesize, alphasize, (buffertype == EGL_LUMINANCE_BUFFER)?"LUMINANCE":(texturetype)?"RGB":"RGBA");
	segl_dbg("\t EGL_SURFACE_TYPE %#x", surfacetype);
	EGLint value;
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_DEPTH_SIZE, &value);
	segl_dbg("\t EGL_DEPTH_SIZE %#x", value);
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_CONFIG_CAVEAT, &value);
	segl_dbg("\t EGL_CONFIG_CAVEAT %#x", value);
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_NATIVE_RENDERABLE, &value);
	segl_dbg("\t EGL_NATIVE_RENDERABLE %#x", value);
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_NATIVE_VISUAL_ID, &value);
	segl_dbg("\t EGL_NATIVE_VISUAL_ID %.4s", (value)?(char*)&value:"none");
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_NATIVE_VISUAL_TYPE, &value);
	segl_dbg("\t EGL_NATIVE_VISUAL_TYPE %#x", value);
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_SAMPLE_BUFFERS, &value);
	segl_dbg("\t EGL_SAMPLE_BUFFERS %#x", value);
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_SAMPLES, &value);
	segl_dbg("\t EGL_SAMPLES %#x", value);
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_CONFORMANT, &value);
	segl_dbg("\t EGL_CONFORMANT %#x", value);
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_LEVEL, &value);
	segl_dbg("\t EGL_LEVEL %#x", value);
	eglGetConfigAttrib(eglDisplay, eglConfig, EGL_MATCH_NATIVE_PIXMAP, &value);
	segl_dbg("\t EGL_MATCH_NATIVE_PIXMAP %#x", value);
	return 0;
}
#endif

static void _egl_makecurrent(EGL_t *dev)
{
	if (eglGetCurrentContext() == dev->eglcontext)
		return;
	if (!eglMakeCurrent(dev->egldisplay, dev->eglsurface, dev->eglsurface, dev->eglcontext))
		err("segl: %s make current error %#x", dev->config->parent.name, eglGetError());
}

static EGL_t *_egl_create(const char *devicename, device_type_e type, EGLConfig_t *config)
{
	uint32_t width = config->parent.width;
	uint32_t height = config->parent.height;

	const EGLProg_ops_t *prog_ops = _prog_ops[0];
	if (config)
		prog_ops = config->prog_ops;
	GLProgram_t *programs = NULL;
	if (type == device_control)
	{
		if (prog_ops->create_controler)
			programs = prog_ops->create_controler(config->programs, width, height);
	}
	else
		programs = prog_ops->create(config->programs, width, height);
	if (programs == NULL)
		return NULL;

	EGL_t *dev = calloc(1, sizeof(*dev));
	dev->config = config;
	dev->program_ops = prog_ops;
	dev->programs = programs;

	dev->type = type;
	warn("segl: create device %ux%u %.4s", width, height, (char *)&dev->config->parent.fourcc);
	return dev;
}

EXT_API EGL_t *segl_create(const char *devicename, device_type_e type, EGLConfig_t *config)
{
	if (type == device_control)
		return _egl_create(devicename, type, config);
	if (type != device_output && type != device_transfer)
	{
		err("segl: %s bad device type", config->parent.name);
		return NULL;
	}
	config->type = type;
	if (!config->transfer.width)
		config->transfer.width = config->parent.width;
	if (!config->transfer.height)
		config->transfer.height = config->parent.height;

	if (config->native == NULL)
		config->native = _natives[0];
	const EGLNative_t * native = config->native;
	if (type == device_transfer && config->export && config->export->native)
	{
		warn("segl: native changed from %s to %s", native->name, config->export->native);
		native = _segl_get_native(config->export->native);
	}

	if (native == NULL)
	{
		err("segl: native is not available");
		return NULL;
	}
	warn("segl: native %s", native->name);
	if (config->export)
		warn("segl: export %s", config->export->name);

	void *nativectx = native->create(config);
	if (nativectx == NULL)
		return NULL;
	EGLDisplay eglDisplay = native->display(nativectx);

	EGLint major, minor;
	if (!eglInitialize(eglDisplay, &major, &minor))
	{
		err("segl: failed to initialize");
		native->destroy(nativectx);
		return NULL;
	}

	if (!eglBindAPI(EGL_OPENGL_ES_API))
	{
		err("segl: failed to bind api EGL_OPENGL_ES_API");
		native->destroy(nativectx);
		return NULL;
	}

	EGLint num_configs;
	eglGetConfigs(eglDisplay, NULL, 0, &num_configs);

#if 0
	// the function eglQueryDmaBufModifiersEXT looks bugged
	uint32_t fourccs[4] = {0};
	int numfourccs = 0;
	eglQueryDmaBufFormatsEXT(eglDisplay, 4, &fourccs[0], &numfourccs);
	for (int i = 0; i < 4 && i < numfourccs; i++)
	{
		dbg("segl: %.4s supported with modifiers:", &fourccs[i]);
		uint64_t modifiers[4] = {0};
		EGLint nummodifiers = 0;
		EGLBoolean external = 0;
		eglQueryDmaBufModifiersEXT(eglDisplay, fourccs[i], 0, NULL, &external, &nummodifiers);
		if (nummodifiers > (sizeof(modifiers)/sizeof(*modifiers)))
			nummodifiers = (sizeof(modifiers)/sizeof(*modifiers));
		eglQueryDmaBufModifiersEXT(eglDisplay, fourccs[i], nummodifiers, modifiers, &external, &nummodifiers);
		for (int j = 0; j < 4 && j < nummodifiers;j++)
		{
			dbg("\t%#llx %s", modifiers[j], external?"ext":"");
		}
	}
#endif
	EGLConfig eglConfigs[20];
	if (num_configs > 20)
	{
		dbg("segl: choose %d/%d configs", 20, num_configs);
		num_configs = 20;
	}
#ifdef DEBUG
	eglGetConfigs(eglDisplay, eglConfigs, sizeof(eglConfigs)/ sizeof(*eglConfigs), &num_configs);
	for (int i = 0; i < num_configs; i++)
	{
		_egl_configinfo(eglDisplay, eglConfigs[i]);
	}
#endif
	if (eglChooseConfig(eglDisplay, native->attributes(nativectx), eglConfigs, num_configs, &num_configs) == EGL_FALSE || num_configs == 0)
	{
		err("segl: failed to choose config: %d (%#x)", num_configs, eglGetError());
		native->destroy(nativectx);
		return NULL;
	}
	dbg("segl: found %d configs", num_configs);
	int configid = 0;
#ifdef DEBUG
	for (int i = 0; i < num_configs; i++)
	{
		_egl_configinfo(eglDisplay, eglConfigs[i]);
	}
#endif

	static const EGLint context_attribs[] = {
		EGL_CONTEXT_MAJOR_VERSION, 2,
		EGL_NONE
	};
	EGLContext eglContext;
	eglContext = eglCreateContext(eglDisplay, eglConfigs[configid], EGL_NO_CONTEXT, context_attribs);
	if (eglContext == NULL)
	{
		err("segl: failed to create context (%#x)", eglGetError());
		native->destroy(nativectx);
		return NULL;
	}

	EGLSurface eglSurface = native->surface(nativectx, eglConfigs[configid]);
	if (eglSurface == EGL_NO_SURFACE)
	{
		err("segl: failed to create egl surface (%#x)", eglGetError());
		native->destroy(nativectx);
		return NULL;
	}
	eglMakeCurrent(eglDisplay, eglSurface, eglSurface, eglContext);

	EGLint minswapinterval = 1;
	eglGetConfigAttrib(eglDisplay, eglConfigs[configid], EGL_MIN_SWAP_INTERVAL, &minswapinterval);
	dbg("segl: swap interval %d", minswapinterval);
	eglSwapInterval(eglDisplay, minswapinterval);

	EGL_t *dev = _egl_create(devicename, type, config);
	if (dev)
	{
		dev->egldisplay = eglDisplay;
		dev->eglconfig = eglConfigs[configid];
		dev->eglcontext = eglContext;
		dev->eglsurface = eglSurface;

		dev->native = native;
		dev->native_ctx = nativectx;
	}
	return dev;
}

static int texture_fromdma(EGL_t *dev, GLBuffer_t *buffer, int dma_fd, size_t size)
{
	GL_Buffer_t *glbuffer = dev->program_ops->buffer.create(dev->programs, "vTexture", "camera");

	uint32_t stride = dev->config->parent.stride;
	if (stride == 0)
		stride = size / dev->config->parent.height;
	uint32_t fourcc;
	fourcc = dev->config->parent.fourcc;
	EGLImageKHR image;
	EGLint attrib_list[] = {
		EGL_IMAGE_PRESERVED_KHR, EGL_TRUE,
		EGL_WIDTH, dev->config->parent.width,
		EGL_HEIGHT, dev->config->parent.height,
		EGL_LINUX_DRM_FOURCC_EXT, fourcc,
		EGL_DMA_BUF_PLANE0_FD_EXT, dma_fd,
		EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
		EGL_DMA_BUF_PLANE0_PITCH_EXT, stride,
		EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (uint32_t)(dev->config->parent.modifiers & ((((uint64_t)1) << 33) - 1)),
		EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, (uint32_t)((dev->config->parent.modifiers>>32) & ((((uint64_t)1) << 33) - 1)),
		EGL_NONE
	};
	dbg("segl: create image for dma %d : %dx%d %u %.4s", dma_fd, dev->config->parent.width, dev->config->parent.height, stride, (char*)&fourcc);
#if TEST_TEXTURE_FORMAT
const uint32_t formats[] =
{
	FOURCC_AB24,
	FOURCC_XB24,
	FOURCC_AR24,
	FOURCC_XR24,
	FOURCC_BGR4,
	FOURCC_BG24,
	FOURCC_RG24,
	FOURCC_RGBA,
	FOURCC_RGBP,
	FOURCC_RG16,
	FOURCC_R8  ,
	FOURCC_R10 ,
	FOURCC_R12 ,
	FOURCC_R16 ,
	FOURCC_GR88,
	FOURCC_GREY,
	FOURCC_YUYV,
	FOURCC_YUY2,
	FOURCC_NV12,
	FOURCC_U008,
	FOURCC_BA81,
	FOURCC_RGGB,
	FOURCC_GRBG,
	FOURCC_GBRG,
	FOURCC_BG10,
	FOURCC_GB10,
	FOURCC_BA10,
	FOURCC_RG10,
	FOURCC_BG12,
	FOURCC_GB12,
	FOURCC_BA12,
	FOURCC_RG12,
	0
};
for (int i = 0; i < sizeof(formats) / sizeof(*formats); i++)
{
	if (formats[i] == 0)
		attrib_list[7] = fourcc;
	else
		attrib_list[7] = formats[i];
#endif
	image = eglCreateImageKHR(
					dev->egldisplay,
					EGL_NO_CONTEXT,
					EGL_LINUX_DMA_BUF_EXT,
					NULL,
					attrib_list);

#if TEST_TEXTURE_FORMAT
	if(image != EGL_NO_IMAGE_KHR)
		warn("seg: %.4s supported", &attrib_list[7]);
}
#endif
	if(image == EGL_NO_IMAGE_KHR)
	{
		err("segl: Image creation error %#x", eglGetError());
		return -1;
	}

	buffer->size = size;
	buffer->pitch = stride;
	buffer->dma_fd = dma_fd;

	dev->program_ops->buffer.attach(glbuffer, image);
	eglDestroyImageKHR(dev->egldisplay, image);
	buffer->private = glbuffer;

	return 0;
}

static int texture_frommem(EGL_t *dev, GLBuffer_t *buffer, void *mem, size_t size)
{
	GL_Buffer_t *glbuffer = dev->program_ops->buffer.create(dev->programs, "vTexture", "camera");

	uint32_t stride = size / dev->config->parent.height;
	EGLImageKHR image;
	dbg("segl: create image for mmap %p : %dx%d %u %.4s", mem, dev->config->parent.width, dev->config->parent.height, stride, (char*)&dev->config->parent.fourcc);
	image = eglCreateImageKHR(
					dev->egldisplay,
					dev->eglcontext,
					EGL_GL_TEXTURE_2D_KHR,
					(EGLClientBuffer)(long)dev->program_ops->buffer.id(glbuffer),
					mem);

	if(image == EGL_NO_IMAGE_KHR)
	{
		err("segl: Image creation error %#X", eglGetError());
		return -1;
	}

	buffer->size = size;
	buffer->pitch = stride;
	buffer->memory = mem;

	dev->program_ops->buffer.attach(glbuffer, image);
	eglDestroyImageKHR(dev->egldisplay, image);
	buffer->private = glbuffer;

	return 0;
}

static int segl_requestbuffer_output(EGL_t *dev, enum buf_type_e t, va_list ap)
{
	int ret = -1;
	_egl_makecurrent(dev);
	switch (t)
	{
		case buf_type_dmabuf:
		{
			int ntargets = va_arg(ap, int);
			int *targets = va_arg(ap, int *);
			size_t size = va_arg(ap, size_t);
			dev->buffers = calloc(ntargets, sizeof(*dev->buffers));
			for (int i = 0; i < ntargets; i++)
			{
				ret = texture_fromdma(dev, &dev->buffers[i], targets[i], size);
				if (ret)
					break;
				dev->buffers[i].id = i;
				dev->nbuffers++;
			}
		}
		break;
		case buf_type_memory:
		{
			int ntargets = va_arg(ap, int);
			void **targets = va_arg(ap, void **);
			size_t size = va_arg(ap, size_t);
			dev->buffers = calloc(ntargets, sizeof(*dev->buffers));
			for (int i = 0; i < ntargets; i++)
			{
				ret = texture_frommem(dev, &dev->buffers[i], targets[i], size);
				if (ret)
					break;
				dev->buffers[i].id = i;
				dev->nbuffers++;
			}
		}
		break;
		default:
		break;
	}
	if (ret == 0)
		warn("segl: input image %ux%u  %.4s %"PRIu64,
			dev->config->parent.width, dev->config->parent.height,
			(char *)&dev->config->parent.fourcc, dev->config->parent.modifiers);
	return ret;
}

static void _egl_releasebuffer(EGL_t *dev, int id)
{
	if (dev->export_ctx && dev->export->releasebuffer)
		dev->export->releasebuffer(dev->export_ctx, &dev->buffers[id]);
	dev->program_ops->buffer.destroy(dev->buffers[id].private);
	dev->buffers[id].memory = NULL;
}

static int segl_requestbuffer_input(EGL_t *dev, enum buf_type_e t, va_list ap)
{
	int ret = -1;
	switch (t)
	{
		case buf_type_dmabuf_master:
		{
			int *ntargets = va_arg(ap, int *);
			int **targets = va_arg(ap, int **);
			size_t *size = va_arg(ap, size_t *);
			if (targets != NULL && dev->buffers[0].dma_fd)
			{
				*targets = calloc(dev->nbuffers, sizeof(int));
				for (int i = 0; i < dev->nbuffers; i++)
				{
					GLBuffer_t *buffer = &dev->buffers[i];
					(*targets)[i] = buffer->dma_fd;
					dbg("segl: export dmabuffer[%d]: %d %u", i, buffer->dma_fd, buffer->size);
				}
				dev->arraybuffers = *targets;
			}
			else
				return -1;
			if (ntargets != NULL)
				*ntargets = dev->nbuffers;
			if (size != NULL)
				*size = dev->buffers[0].size;
			ret = (dev->nbuffers == 0);
		}
		break;
		case buf_type_memory:
		{
			int ntargets = va_arg(ap, int);
			void **targets = va_arg(ap, void **);
			size_t size = va_arg(ap, size_t);
			/// here we can use several buffers
			dev->nbuffers = ntargets;
			for (int i = 0; i < ntargets && i < dev->nbuffers; i++)
			{
				if (dev->buffers[i].size > size)
					err("segl: output buffer is too small for the image");
				dev->buffers[i].memory = targets[i];
				if (size > 0)
					dev->buffers[i].size = size;
				dbg("segl: push data into buffer %p (%u)", dev->buffers[i].memory, dev->buffers[i].size);
			}
			ret = 0;
		}
		break;
		case buf_type_memory_master:
		{
			int *ntargets = va_arg(ap, int *);
			void ***targets = va_arg(ap, void ***);
			size_t *size = va_arg(ap, size_t *);
			if (targets != NULL && dev->buffers[0].memory)
			{
				*targets = calloc(dev->nbuffers, sizeof(**targets));
				for (int i = 0; i < dev->nbuffers; i++)
				{
					(*targets)[i] = dev->buffers[i].memory;
					dbg("segl: export memory[%d]: %p %u", i, dev->buffers[i].memory, dev->buffers[i].size);
				}
				dev->arraybuffers = *targets;
			}
			else
				return -1;
			if (ntargets != NULL)
				*ntargets = dev->nbuffers;
			if (size != NULL)
				*size = dev->buffers[0].size;
			ret = (dev->nbuffers == 0);
		}
		break;
		default:
		break;
	}
	return ret;
}

EXT_API int segl_requestbuffer(EGL_t *dev, enum buf_type_e t, ...)
{
	int ret = -1;
	va_list ap;
	va_start(ap, t);
	if (dev->type != device_input)
		ret = segl_requestbuffer_output(dev, t, ap);
	else
		ret = segl_requestbuffer_input(dev, t, ap);
	va_end(ap);
	return ret;
}

EXT_API EGL_t *segl_duplicate(EGL_t *dev, EGLConfig_t **pconfig)
{
	EGL_t *dup = NULL;
	if (dev->type != device_transfer)
	{
		err("segl: device may not support duplication");
		return NULL;
	}
	dev->type = device_output;
	dup = malloc(sizeof(*dup));
	if (!dup)
		return NULL;
	memcpy(dup, dev, sizeof(*dup));
	*pconfig = malloc(sizeof(*(dup->config)));
	memcpy(*pconfig, dev->config, sizeof(*(dup->config)));
	memset(&(*pconfig)->parent, 0, sizeof((*pconfig)->parent));
	sconfig_mergedefinition(&(*pconfig)->parent, &dev->config->transfer);
	sconfig_mergedefinition(&(*pconfig)->parent, &dev->config->parent);
	if (!dev->config->transfer.stride)
		(*pconfig)->parent.stride = 0;
	dup->config = *pconfig;
	uint32_t width = dup->config->parent.width;
	uint32_t height = dup->config->parent.height;
	uint32_t fourcc = dup->config->parent.fourcc;
	dup->type = device_input;
	dev->dup = dup;
	dup->export = _exports[0];
	if (dup->config->export)
		dup->export = dup->config->export;
	_egl_makecurrent(dev);
	dup->export_ctx = dup->export->create(dup, dev->egldisplay, dev->eglcontext);
	if (!dup->export_ctx)
	{
		err("segl: impossible to export data");
		free(dup);
		return NULL;
	}
	warn("segl: create device export %ux%u %.4s with %s", width, height, (char*)&fourcc, dup->export->name);

	dup->nbuffers = 0;
	const FourccFormat_t *fformat = fourcc_getformat(fourcc);
	size_t size = width;
	size *= height;
	size *= fformat->stride_factor[0];
	dup->buffers = calloc(dup->config->nbuffers, sizeof(*dup->buffers));
	for (int i = 0; i < dup->config->nbuffers; i++, dup->nbuffers++)
	{
		dup->buffers[i].id = i;
		dup->buffers[i].size = size;
		dup->buffers[i].pitch = fformat->stride_factor[0];
		if (dup->export->setbuffer(dup->export_ctx, &dup->buffers[i]) < 0)
		{
			err("segl: export %s not usable", dup->export->name);
			/// release the buffers already given (and the failed one), then the export
			for (int j = 0; j <= i; j++)
				_egl_releasebuffer(dup, j);
			dup->export->destroy(dup->export_ctx);
			free(dup->buffers);
			dev->dup = NULL;
			free(dup);
			return NULL;
		}
	}
	/// the export may align the lines
	if (dup->config->parent.stride == 0 && dup->nbuffers > 0 &&
		dup->buffers[0].pitch >= width * fformat->stride_factor[0])
		dup->config->parent.stride = dup->buffers[0].pitch;
	if (dup->config->parent.modifiers == 0 && dup->nbuffers > 0 && dup->buffers[0].modifiers)
	{
		dup->config->parent.modifiers = dup->buffers[0].modifiers;
		warn("segl: export %s gives the format modifier %#"PRIx64, dup->export->name, dup->config->parent.modifiers);
	}
	return dup;
}

static GLBuffer_t *_egl_firstqueuedbuffer(EGL_t *dev)
{
	int id = 0;
	if (dev->fifoend)
		id = (dev->fifoend->id + 1) % dev->nbuffers;
	if (dev->buffers[id].state == queued)
		return &dev->buffers[id];
	/// this should arrive only if the next plugin lost a buffer
	id = 0;
	while (id < dev->nbuffers && dev->buffers[id].state != queued) id++;
	if (id == dev->nbuffers)
		return NULL;
	return &dev->buffers[id];
}

static int _egl_pushbuffer(EGL_t *dev, int id)
{
	if (dev->nfifos == dev->nbuffers)
	{
		errno = EAGAIN;
		return -1;
	}

	GLBuffer_t *buffer = &dev->buffers[id];
	buffer->state = queued;
	if (dev->fifo)
	{
		dev->fifoend->next = buffer;
	}
	else
		dev->fifo = buffer;
	dev->fifoend = buffer;
	dev->nfifos++;

	return dev->nfifos;
}

static int _egl_popbuffer(EGL_t *dev)
{
	if (dev->fifo == NULL)
	{
		errno = EAGAIN;
		return -1;
	}
	GLBuffer_t *buffer = dev->fifo;
	if (buffer->state != ready)
	{
		errno = EAGAIN;
		return -1;
	}
	dev->fifo = dev->fifo->next;
	dev->nfifos--;
	buffer->next = NULL;
	return buffer->id;
}

#ifdef EGL_KHR_fence_sync
static PFNEGLCREATESYNCKHRPROC _eglCreateSyncKHR = NULL;
static PFNEGLDESTROYSYNCKHRPROC _eglDestroySyncKHR = NULL;
static PFNEGLCLIENTWAITSYNCKHRPROC _eglClientWaitSyncKHR = NULL;
#endif
#ifdef EGL_ANDROID_native_fence_sync
static PFNEGLDUPNATIVEFENCEFDANDROIDPROC _eglDupNativeFenceFDANDROID = NULL;
#endif

enum
{
	SEGL_FENCE_NONE,
	SEGL_FENCE_KHR,
	SEGL_FENCE_NATIVE,
};

static int _egl_initfence(EGL_t *dev, GL_Buffer_t *out)
{
	if (out == NULL)
		return 0;
#ifdef EGL_KHR_fence_sync
	if (_egl_hasextension(dev->egldisplay, "EGL_KHR_fence_sync"))
	{
		_eglCreateSyncKHR = (void *)eglGetProcAddress("eglCreateSyncKHR");
		_eglDestroySyncKHR = (void *)eglGetProcAddress("eglDestroySyncKHR");
		_eglClientWaitSyncKHR = (void *)eglGetProcAddress("eglClientWaitSyncKHR");
		if (_eglCreateSyncKHR && _eglDestroySyncKHR && _eglClientWaitSyncKHR)
		{
#if defined(EGL_ANDROID_native_fence_sync) && (defined(SEGL_INFLIGHT) || defined(SEGL_FENCEFD))
			if (_egl_hasextension(dev->egldisplay, "EGL_ANDROID_native_fence_sync"))
				_eglDupNativeFenceFDANDROID = (void *)eglGetProcAddress("eglDupNativeFenceFDANDROID");
			if (_eglDupNativeFenceFDANDROID)
			{
				dbg("segl: %s waits the rendering with EGL native fences", dev->config->parent.name);
				return SEGL_FENCE_NATIVE;
			}
#endif
			dbg("segl: %s waits the rendering with EGL fences", dev->config->parent.name);
			return SEGL_FENCE_KHR;
		}
	}
#endif
	warn("segl: EGL_KHR_fence_sync not available, %s doesn't wait the end of the rendering",
		dev->config->parent.name);
	return SEGL_FENCE_NONE;
}

static void _egl_createfence(EGL_t *dev, GLBuffer_t *buffer)
{
#ifdef EGL_KHR_fence_sync
	EGLenum type = EGL_SYNC_FENCE_KHR;
#ifdef EGL_ANDROID_native_fence_sync
	if (dev->fence == SEGL_FENCE_NATIVE)
		type = EGL_SYNC_NATIVE_FENCE_ANDROID;
#endif
	EGLSyncKHR sync = _eglCreateSyncKHR(dev->egldisplay, type, NULL);
	if (sync == EGL_NO_SYNC_KHR)
	{
		err("segl: fence error %#x", eglGetError());
		return;
	}
	/// the swap of a pbuffer does nothing: sends the commands to the GPU now
	if (dev->program_ops->flush)
		dev->program_ops->flush(dev->programs);
	buffer->sync = sync;
	buffer->syncfd = -1;
#ifdef EGL_ANDROID_native_fence_sync
	/// the file descriptor exists only after the flush
	if (dev->fence == SEGL_FENCE_NATIVE)
	{
		buffer->syncfd = _eglDupNativeFenceFDANDROID(dev->egldisplay, sync);
		if (buffer->syncfd < 0)
			err("segl: %s fence without file descriptor %#x", dev->config->parent.name, eglGetError());
	}
#endif
#endif
}

static void _egl_destroyfence(EGL_t *dev, GLBuffer_t *out)
{
#ifdef EGL_KHR_fence_sync
	if (out->sync && _eglDestroySyncKHR)
		_eglDestroySyncKHR(dev->egldisplay, out->sync);
#endif
	if (out->sync && out->syncfd >= 0)
		close(out->syncfd);
	out->syncfd = -1;
	out->sync = NULL;
}

static int _egl_waitfence(EGL_t *dev, GLBuffer_t *buffer)
{
#ifdef EGL_KHR_fence_sync
	if (buffer->sync == NULL || _eglClientWaitSyncKHR == NULL)
		return 0;
	EGLTimeKHR timeout = (buffer->syncfd >= 0)? 0 : 1000000000ULL;
	EGLint ret = _eglClientWaitSyncKHR(dev->egldisplay, buffer->sync,
			EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, timeout);
	if (ret == EGL_TIMEOUT_EXPIRED_KHR && timeout == 0)
	{
		errno = EAGAIN;
		return -1;
	}
	if (ret != EGL_CONDITION_SATISFIED_KHR)
		err("segl: %s buffer %d rendering not finished (%#x)", dev->config->parent.name, buffer->id, ret);
#endif
	_egl_destroyfence(dev, buffer);
	return 0;
}

#if !defined(SEGL_INFLIGHT) && defined(SEGL_FENCEFD)
static int _egl_inputdone(EGL_t *dev, GLBuffer_t *buffer)
{
#ifdef EGL_KHR_fence_sync
	GLBuffer_t *out = buffer->out;
	if (dev->fence != SEGL_FENCE_NATIVE || out == NULL || out->sync == NULL)
		return 1;
	EGLint ret = _eglClientWaitSyncKHR(dev->egldisplay, out->sync, 0, 0);
	return (ret != EGL_TIMEOUT_EXPIRED_KHR);
#else
	return 1;
#endif
}
#endif

EXT_API int segl_start(EGL_t *dev)
{
	if (dev->type == device_input)
	{
		dbg("segl: %s start buffers enqueuing", dev->config->parent.name);
		for (int i = 0; i < dev->nbuffers; i++)
		{
			if (segl_queue(dev, i, NULL, 0, 0))
				return -1;
		}
		dev->fifo = NULL;
		dev->nfifos = 0;
		return 0;
	}

	// initialize the first program with the output framebuffer
	GL_Buffer_t *out = NULL;
	if (dev->dup)
		out = dev->dup->export->out(dev->dup->export_ctx);
	_egl_makecurrent(dev);
	dev->program_ops->setup(dev->programs, out);
	dev->fence = _egl_initfence(dev, out);
#ifdef SEGL_INFLIGHT
	dev->depth = 1;
	dev->ninflight = 0;
	if (dev->fence && dev->config->inflight > 1)
	{
		dev->depth = dev->config->inflight;
		if (dev->native->inflight >= 0 && dev->depth > dev->native->inflight)
			dev->depth = (dev->native->inflight > 0)? dev->native->inflight : 1;
	}
	else if (dev->config->inflight > 1)
		warn("segl: %s renders only 1 image at the same time without fence", dev->config->parent.name);
	if (dev->depth > 1)
		dbg("segl: %s renders up to %d images at the same time", dev->config->parent.name, dev->depth);
#endif
	return 0;
}

EXT_API int segl_stop(EGL_t *dev)
{
	if (dev->type == device_input)
		return 0;
	eglMakeCurrent(dev->egldisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	return 0;
};

static void _egl_pushoutbuffer(EGL_t *dev, GLBuffer_t *out)
{
	if (out && _egl_pushbuffer(dev->dup, out->id) > 0)
		out->state = ready;
	else if (dev->dup)
	{
		if (out)
		{
#ifndef SEGL_INFLIGHT
			_egl_destroyfence(dev, out);
#endif
			out->state = queued;
		}
		dbg("segl: %s frame dropped, no free buffer", dev->config->parent.name);
	}
}

static int _egl_flushfifo(EGL_t *dev)
{
	GLBuffer_t *buffer = dev->fifo;
#ifdef SEGL_INFLIGHT
	for (; buffer != NULL && buffer->state != queued; buffer = buffer->next);
	if (buffer == NULL || dev->ninflight >= dev->depth)
		return 0;
#endif
#ifndef SEGL_FASTGPU
	_egl_makecurrent(dev);
#endif
	EGL_t *dup = dev->dup;
	GLBuffer_t *out = NULL;
	if (dup)
	{
		out = _egl_firstqueuedbuffer(dup);
#ifndef SEGL_INFLIGHT
		/// with a fence, the image is only into the output buffer: no rendering without it
		if (out == NULL && dev->fence)
		{
			buffer->state = ready;
			dbg("segl: %s frame dropped, no free buffer", dev->config->parent.name);
			return 0;
		}
#endif
		if (out)
			out->state = reserved;
		buffer->out = out;
		if (dup->export->submit && dup->export->submit(dup->export_ctx, out))
			goto drop;
	}
	dev->program_ops->run(dev->programs, buffer->private);
	errno = 0;
	if (eglSwapBuffers(dev->egldisplay, dev->eglsurface) == EGL_FALSE)
		err("EGL swapbuffers error %m");
	// errno is set to EAGAIN after eglSwapBuffers
	errno = 0;
#ifndef SEGL_INFLIGHT
	/// the consumer waits the end of the rendering with the fence of the output buffer
	if (out && dev->fence)
		_egl_createfence(dev, out);
#else
	if (dev->fence)
		_egl_createfence(dev, buffer);
#endif
	int ret = dev->native->flush(dev->native_ctx);
	if (ret)
		goto drop;
#ifndef SEGL_INFLIGHT
	buffer->state = ready;
	_egl_pushoutbuffer(dev, out);
	return 0;
#else
	buffer->state = rendering;
	dev->ninflight++;
	/// the next images of the fifo
	return _egl_flushfifo(dev);
#endif

drop:
#ifdef SEGL_INFLIGHT
	_egl_destroyfence(dev, buffer);
#endif
	if (out)
	{
#ifndef SEGL_INFLIGHT
		_egl_destroyfence(dev, out);
#endif
		out->state = queued;
	}
	buffer->out = NULL;
#ifndef SEGL_INFLIGHT
	buffer->state = dequeued;
#endif
	return -1;
}

EXT_API int segl_queue(EGL_t *dev, int id, void *mem, size_t bytesused, int flags)
{
	errno = 0;

	if (id < 0 || id >= dev->nbuffers)
	{
		err("segl: unknown buffer id %d", id);
		return -1;
	}
	GLBuffer_t *buffer = &dev->buffers[id];

	if (dev->type == device_input)
	{
		buffer->state = queued;
		return 0;
	}

	buffer->modifiers = 0;
	if (flags & FB_FLAGS_MODIFIER)
		buffer->modifiers = dev->config->parent.modifiers;

	int ret = _egl_pushbuffer(dev, id);
	if (ret < 0)
		return -1;
#ifndef SEGL_INFLIGHT
	if (ret == 1)
		return _egl_flushfifo(dev);
#else
	buffer->out = NULL;
	if (_egl_flushfifo(dev) < 0)
	{
		err("segl: %s rendering error", dev->config->parent.name);
		return -1;
	}
#endif
	return 0;
}

EXT_API int segl_dequeue(EGL_t *dev, void **mem, size_t *bytesused, int *flags)
{
	int ret = 0;
	errno = 0;
	if (dev->type == device_input)
	{
#ifndef SEGL_INFLIGHT
		/// the end of the rendering of the oldest buffer,
		/// blocking without SEGL_FENCEFD, with the fence fd otherwise
		ret = (dev->fifo)? _egl_waitfence(dev, dev->fifo) : 0;
		if (ret < 0)
			return -1;
#endif
		/// the export may write the buffer after the rendering (drm writeback):
		/// its flush returns 1 until the buffer is written, without blocking
		if (dev->fifo && dev->fifo->state == ready &&
			dev->export->flush(dev->export_ctx, dev->fifo) > 0)
		{
			errno = EAGAIN;
			return -1;
		}
		int id = _egl_popbuffer(dev);
		if (id < 0)
			return -1;
		GLBuffer_t *buffer = &dev->buffers[id];
		if (mem)
			*mem = buffer->memory;

		if (flags && buffer->modifiers)
			*flags |= FB_FLAGS_MODIFIER;
		if (bytesused)
			*bytesused = buffer->size;
		buffer->state = dequeued;
		return buffer->id;
	}
#ifndef SEGL_INFLIGHT
#ifdef SEGL_FENCEFD
	if (dev->fifo && !_egl_inputdone(dev, dev->fifo))
	{
		errno = EAGAIN;
		return -1;
	}
#endif
#else
	GLBuffer_t *buffer = dev->fifo;
	if (buffer && buffer->state == queued && _egl_flushfifo(dev) < 0)
		return -1;
	if (buffer == NULL || buffer->state != rendering)
	{
		errno = EAGAIN;
		return -1;
	}
#endif
#ifndef SEGL_INFLIGHT
	ret = dev->native->sync(dev->native_ctx);
	if (ret < 0)
		return -1;
	int id = _egl_popbuffer(dev);
	if (id < 0)
		return -1;
	GLBuffer_t *buffer = &dev->buffers[id];
	buffer->state = dequeued;
	buffer->out = NULL;

#endif
#ifndef SEGL_FASTGPU
	_egl_makecurrent(dev);
#endif
#ifdef SEGL_INFLIGHT
	/// waits the end of the oldest image only, the next ones go on rendering
	if (_egl_waitfence(dev, buffer) < 0)
		return -1;
#endif
	dev->program_ops->stop(dev->programs, buffer->private);
#ifdef SEGL_INFLIGHT
	ret = dev->native->sync(dev->native_ctx);
	if (ret < 0)
		return -1;
#endif
#ifndef SEGL_INFLIGHT
	if (dev->nfifos > 0 && _egl_flushfifo(dev))
		return -1;
#else
	buffer->state = ready;
	dev->ninflight--;
	GLBuffer_t *out = buffer->out;
	buffer->out = NULL;
	_egl_pushoutbuffer(dev, out);
	int id = _egl_popbuffer(dev);
	if (id < 0)
		return -1;
	buffer->state = dequeued;
	if (_egl_flushfifo(dev) < 0)
		return -1;
	errno = 0;
#endif
	return id;
}

EXT_API int segl_fd(EGL_t *dev, int writer)
{
#ifndef SEGL_INFLIGHT
#ifdef SEGL_FENCEFD
	if (dev->type == device_input && !writer && dev->fifo && dev->fifo->sync && dev->fifo->syncfd >= 0)
		return dev->fifo->syncfd;
	if (dev->type != device_input && writer == 2 && dev->fifo && !_egl_inputdone(dev, dev->fifo))
		return dev->fifo->out->syncfd;
#endif
#else
	if (dev->type != device_input && dev->fence == SEGL_FENCE_NATIVE && writer)
	{
		/// the end of the oldest rendering wakes up the main loop (readable fd)
		if (writer == 1)
			return -1;
		if (dev->nfifos == 0)
			return 0;
		if (dev->fifo->state == rendering && dev->fifo->sync && dev->fifo->syncfd >= 0)
			return dev->fifo->syncfd;
		return -1;
	}
#endif
	if (writer && dev->nfifos == 0)
		return 0;
	if (writer == 2 && dev->type != device_input)
		return dev->native->fd(dev->native_ctx);
	if (writer)
		return -1;
	if (dev->type == device_input)
		return dev->export->fd(dev->export_ctx);
	return dev->native->fd(dev->native_ctx);
}

const EGLConfig_t *segl_config(EGL_t *dev)
{
	return dev->config;
}

const EGLProg_ops_t *segl_engine(EGL_t *dev)
{
	return dev->program_ops;
}

GLProgram_t *segl_program(EGL_t *dev)
{
	return dev->programs;
}

EXT_API void segl_destroy(EGL_t *dev)
{
	_egl_makecurrent(dev);
	for (int i = 0; i < dev->nbuffers; i++)
	{
		_egl_destroyfence(dev, &dev->buffers[i]);
		_egl_releasebuffer(dev,i);
	}
	if (dev->export_ctx)
		dev->export->destroy(dev->export_ctx);
	if (dev->type != device_input)
	{
		dev->program_ops->destroy(dev->programs);
		eglDestroySurface(dev->egldisplay, dev->eglsurface);
		eglDestroyContext(dev->egldisplay, dev->eglcontext);
		dev->native->destroy(dev->native_ctx);
	}
	if (dev->arraybuffers)
		free(dev->arraybuffers);
	if (dev->dup == NULL && dev->config->program)
		free(dev->config->program);
	if (dev->dup == NULL && dev->config->device)
		free(dev->config->device);
	if (dev->config)
		free(dev->config);
	free(dev);
}

DeviceConf_t * segl_createconfig(const char *name)
{
	EGLConfig_t *devconfig = NULL;
	devconfig = calloc(1, sizeof(EGLConfig_t));
#ifdef HAVE_JANSSON
	devconfig->parent.ops.loadconfiguration = segl_loadjsonconfiguration;
#endif
	devconfig->nbuffers = MAX_BUFFERS;
	devconfig->export = NULL;
	devconfig->native = NULL;
	const char *device = sconfig_option(name, "device=");
	if (device)
	{
		devconfig->device = sconfig_dupoption(device);
	}
	const char *program = sconfig_option(name, "program=");
	if (program)
	{
		devconfig->program = sconfig_dupoption(program);
	}
	const char *native = sconfig_option(name, "native=");
	if (native != NULL)
	{
		devconfig->native = _segl_get_native(native + 7);
	}
	const char *export = sconfig_option(name, "export=");
	if (export != NULL)
	{
		devconfig->export = _segl_get_export(export + 7);
	}
	if (sconfig_option(name, "noprogram") != NULL)
		devconfig->mode |= SEGL_NOPROGRAM;
	const char *nbuffers = sconfig_option(name, "nbuffers=");
	if (nbuffers)
		devconfig->nbuffers = sconfig_intoption(nbuffers);
	if (!devconfig->nbuffers)
		devconfig->nbuffers = MAX_BUFFERS;
#ifdef SEGL_INFLIGHT
	const char *inflight = sconfig_option(name, "inflight=");
	if (inflight)
		devconfig->inflight = sconfig_intoption(nbuffers);(inflight);
#endif
	return (DeviceConf_t *)devconfig;
}

static const EGLNative_t *_segl_get_native(const char *name)
{
	const EGLNative_t *native = NULL;
	size_t length = strcspn(name,",");
	for (int i = 0; i < sizeof(_natives) / sizeof(*_natives) && _natives[i]; i++)
	{
		if (!strncmp(_natives[i]->name, name, length))
		{
			native = _natives[i];
			break;
		}
	}
	return native;
}

static const EGLExport_t *_segl_get_export(const char *name)
{
	const EGLExport_t *export= NULL;
	size_t length = strcspn(name,",");
	for (int i = 0; i < sizeof(_exports) / sizeof(*_exports) && _exports[i]; i++)
	{
		if (!strncmp(_exports[i]->name, name,length))
		{
			export = _exports[i];
			break;
		}
	}
	return export;
}

#ifdef HAVE_JANSSON
#include <jansson.h>

int segl_loadjsonsettings(EGL_t *dev, void *entry)
{
	json_t *jconfig = entry;
	json_t *jprograms = json_object_get(jconfig, "programs");
	if (dev->program_ops->loadjsonsetting)
		return dev->program_ops->loadjsonsetting(dev->programs, jprograms);
	return 0;
}

int segl_loadjsonconfiguration(void *arg, void *entry)
{
	json_t *jconfig = entry;
	EGLConfig_t *config = (EGLConfig_t *)arg;

	const EGLProg_ops_t *prog_ops = _prog_ops[0];
	json_t *jengine = json_object_get(jconfig, "engine");
	json_t *jprograms = json_object_get(jconfig, "programs");
	if (config->program && jprograms && json_is_array(jprograms))
	{
		json_t *jprogram = NULL;
		int i = 0;
		json_array_foreach(jprograms, i, jprogram)
		{
			json_t *name = json_object_get(jprogram, "name");
			if (name == NULL || strstr(config->program, json_string_value(name)) == NULL)
				continue;
			json_t *disable = json_object_get(jprogram, "disable");
			if (disable && json_is_true(disable))
			{
				json_object_set(jprogram, "disable", json_false());
			}
		}
	}
	for (int i = 0; !(config->mode & SEGL_NOPROGRAM) && i < sizeof(_prog_ops)/sizeof(*_prog_ops); i++)
	{
		if (_prog_ops[i])
		{
			if (jengine && json_is_string(jengine) &&
				strcmp(json_string_value(jengine), _prog_ops[i]->name))
				continue;
			if (_prog_ops[i]->loadjsonconfiguration(&config->programs, jprograms))
				continue;
			prog_ops = _prog_ops[i];
			break;
		}
	}
	if (config->prog_ops == NULL)
		config->prog_ops = prog_ops;

	json_t *native = json_object_get(jconfig, "native");
	if (native && json_is_array(native))
	{
		native = json_array_get(native, 0);
	}
	if (native && json_is_string(native) && config->native == NULL)
	{
		const char *value = json_string_value(native);
		config->native = _segl_get_native(value);
	}
	json_t *device = json_object_get(jconfig, "device");
	if (device && config->device == NULL && json_is_string(device))
	{
		const char *value = json_string_value(device);
		config->device = strdup(value);
	}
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
	json_t *export = json_object_get(jconfig, "export");
	if (!export)
		export = json_object_get(transfer, "export");
	if (export && json_is_string(export) && config->export == NULL)
	{
		const char *value = json_string_value(export);
		config->export = _segl_get_export(value);
	}
	json_t *nbuffers = json_object_get(jconfig, "nbuffers");
	if (nbuffers && config->nbuffers == MAX_BUFFERS && json_is_integer(nbuffers))
		config->nbuffers = json_integer_value(nbuffers);
#ifdef SEGL_INFLIGHT
	json_t *inflight = json_object_get(jconfig, "inflight");
	if (inflight && config->inflight == 0 && json_is_integer(inflight))
		config->inflight = json_integer_value(inflight);
#endif

	return 0;
}

typedef int (*definition_cb)(void *arg, ImageDefinition_t *image);
static int _egl_parsedefinition(EGL_t *dev, definition_cb cb, void *arg)
{
	return -1;
}

typedef struct _JSON_Cb_Arg_s _JSON_Cb_Arg_t;
struct _JSON_Cb_Arg_s
{
	json_t *array;
	void *dev;
	int all;
};

static int _egl_setjsondefinition(void *arg, ImageDefinition_t *image)
{
	_JSON_Cb_Arg_t *definitions = (_JSON_Cb_Arg_t *)arg;
	json_t *definition = json_object();
	json_object_set_new(definition, "width", json_integer(image->width));
	json_object_set_new(definition, "height", json_integer(image->height));
	if (image->stride)
		json_object_set_new(definition, "stride", json_integer(image->stride));
	json_object_set_new(definition, "fourcc", json_sprintf("%.4s", (char*)&image->fourcc));
	json_array_append_new(definitions->array, definition);
	return 0;
}

int segl_capabilities(EGL_t *dev, json_t *capabilities, int all)
{
	if (all)
	{
		json_t *native = json_array();
		for (int i = 0; i < sizeof(_natives) / sizeof(*_natives) && _natives[i]; i++)
			json_array_append_new(native, json_string(_natives[i]->name));
		json_object_set_new(capabilities, "native", native);
	}
	else
		json_object_set_new(capabilities, "native", json_string(dev->native->name));
	_JSON_Cb_Arg_t definitions;
	definitions.array = json_array();
	definitions.all = all;
	definitions.dev = dev;
	_egl_parsedefinition(dev, _egl_setjsondefinition, &definitions);
	json_object_set_new(capabilities, "definition", definitions.array);
	return 0;
}

#endif //HAVE_JANSSON

const FastVideoDevice_ops_t segl_ops = {
	.name = "gpu",
	.createconfig = segl_createconfig,
	.create = (FastVideoDevice_create_t)segl_create,
	.duplicate = (FastVideoDevice_duplicate_t)segl_duplicate,
	.loadsettings = (FastVideoDevice_loadsettings_t)segl_loadjsonsettings,
	.requestbuffer = (FastVideoDevice_requestbuffer_t)segl_requestbuffer,
	.eventfd = (FastVideoDevice_eventfd_t)segl_fd,
	.start = (FastVideoDevice_start_t)segl_start,
	.stop = (FastVideoDevice_stop_t)segl_stop,
	.dequeue = (FastVideoDevice_dequeue_t)segl_dequeue,
	.queue = (FastVideoDevice_queue_t)segl_queue,
	.destroy = (FastVideoDevice_destroy_t)segl_destroy,
};

#include <dlfcn.h>

static void __attribute__ ((constructor)) segl_init()
{
	_egl_initprototypes();

	fastvideodevice_ops_append_t _fastvideodevice_ops_append;
	void *hdl = dlopen(NULL, RTLD_NOW);
	_fastvideodevice_ops_append = dlsym(hdl, "fastvideodevice_ops_append");
	if (_fastvideodevice_ops_append)
	{
		_fastvideodevice_ops_append(&segl_ops);
	}
}
