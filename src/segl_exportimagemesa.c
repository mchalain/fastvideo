#include <stdint.h>
#include <inttypes.h>
#include <unistd.h>

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include "segl.h"
#include "log.h"

#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL
#endif

#define EXPORT_RENDER 0

#ifndef EGL_EGLEXT_PROTOTYPES
#ifdef EGL_KHR_image
static PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR = NULL;
static PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR = NULL;
#else
#error "Mesa export not available"
#endif
#ifdef EGL_MESA_image_dma_buf_export
static PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC eglExportDMABUFImageQueryMESA = NULL;
static PFNEGLEXPORTDMABUFIMAGEMESAPROC eglExportDMABUFImageMESA = NULL;
#endif

static int _egl_initprototypes(void)
{
#ifdef EGL_MESA_image_dma_buf_export
	eglExportDMABUFImageQueryMESA = (void *) eglGetProcAddress("eglExportDMABUFImageQueryMESA");
	if(eglExportDMABUFImageQueryMESA == NULL)
	{
		return -1;
	}
	eglExportDMABUFImageMESA = (void *) eglGetProcAddress("eglExportDMABUFImageMESA");
	if(eglExportDMABUFImageMESA == NULL)
	{
		return -1;
	}
#endif
#ifdef EGL_KHR_image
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
#endif
	return 0;
}
#endif

typedef struct EGLExportImageMesa_s EGLExportImageMesa_t;
struct EGLExportImageMesa_s
{
	EGL_t *egl;
	const EGLConfig_t *config;
	EGLDisplay egldisplay;
	EGLContext eglcontext;
	GLuint rbo;
	GL_Buffer_t *out;
};

static void *_egl_export_create(EGL_t *dev, EGLDisplay eglDisplay, EGLContext eglContext)
{
	EGLExportImageMesa_t *ctx = calloc(1, sizeof(*ctx));
	ctx->egl = dev;
	ctx->config = segl_config(dev);
	ctx->egldisplay = eglDisplay;
	ctx->eglcontext = eglContext;

	uint32_t width = ctx->config->parent.width;
	uint32_t height = ctx->config->parent.height;
	GLint glget = 0;
	glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &glget);
	if (glget <= width)
		warn("segl: width to large max %d", glget);
	if (glget <= height)
		warn("segl: width to height max %d", glget);


#if EXPORT_RENDER
	const FourccFormat_t *fformat = fourcc_getformat(config->parent.fourcc);

	/*  Framebuffer */
	glGenFramebuffers(1, &ctx->fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo);
	ctx->out.textype = GL_RENDERBUFFER;
	ctx->out.egltarget = EGL_GL_RENDERBUFFER;

	glGenRenderbuffers(1, &ctx->texture);
	glBindRenderbuffer(GL_RENDERBUFFER, ctx->texture);
	GLuint format = fformat->internal;
	/* Storage must be one of: */
	/* GL_RGBA4, GL_RGB565, GL_RGB5_A1, GL_DEPTH_COMPONENT16, GL_STENCIL_INDEX8. */
	glRenderbufferStorage(ctx->out.textype, format, width, height);
	dbg("segl: renderbuffer %lux%lu %#x/%#x", width, height, format, fformat->internal);
	GLuint glerror = glGetError();
	if (glerror)
	{
		err ("segl: Renderbuffer error %#x", glerror);
		return NULL;
	}

	//glGetRenderbufferParameteriv(ctx->textype, GL_RENDERBUFFER_SAMPLES, &samples);
	glGetRenderbufferParameteriv(ctx->out.textype, GL_RENDERBUFFER_INTERNAL_FORMAT, &format);
	glGetRenderbufferParameteriv(ctx->out.textype, GL_RENDERBUFFER_WIDTH, &width);
	glGetRenderbufferParameteriv(ctx->out.textype, GL_RENDERBUFFER_HEIGHT, &height);

	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		ctx->out.textype, ctx->texture);
	/* Sanity check. */
	GLint ret = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if (ret != GL_FRAMEBUFFER_COMPLETE)
	{
		err("segl: generator failed for %.4s", (char *)&ctx->config->parent.fourcc);
		return NULL;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
#else
	GLProgram_t *prog = segl_program(ctx->egl);
	const EGLProg_ops_t *engine = segl_engine(ctx->egl);
	ctx->out = engine->buffer.create(prog, "export", "out");
	if (ctx->out == NULL)
	{
		err("segl: imagemesa output buffer error");
		free(ctx);
		return NULL;
	}
	if (engine->setoutput == NULL)
		warn("segl: imagemesa shares one image between the buffers with engine %s", engine->name);
#endif
	return ctx;
}

static GL_Buffer_t *_egl_export_out(void *arg)
{
	EGLExportImageMesa_t *ctx = (EGLExportImageMesa_t *)arg;
	return ctx->out;
}

static EGLImage _egl_export_image(EGLExportImageMesa_t *ctx, GL_Buffer_t *glbuffer)
{
	const EGLProg_ops_t *engine = segl_engine(ctx->egl);
	GLuint fbo = 0;
	if (glbuffer && engine->buffer.framebuffer)
		fbo = engine->buffer.framebuffer(glbuffer);
	if (fbo == 0)
	{
		err("segl: imagemesa needs the output framebuffer, not available with engine %s", engine->name);
		return EGL_NO_IMAGE;
	}

	GLint binding = 0;
	GLint type = GL_NONE;
	GLint name = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &binding);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
	if (type != GL_NONE)
		glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
				GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
	glBindFramebuffer(GL_FRAMEBUFFER, binding);

	EGLenum target;
	switch (type)
	{
	/// GLES2 attaches only 2D textures (or a face of cube map, never used here)
	case GL_TEXTURE:
		target = EGL_GL_TEXTURE_2D_KHR;
	break;
	case GL_RENDERBUFFER:
		target = EGL_GL_RENDERBUFFER_KHR;
	break;
	default:
		err("segl: imagemesa framebuffer %u without color attachment", fbo);
		return EGL_NO_IMAGE;
	}

	const EGLint attributes[] = {
		EGL_IMAGE_PRESERVED_KHR, EGL_TRUE,
		EGL_NONE,
	};
	EGLImage image = eglCreateImageKHR(ctx->egldisplay, ctx->eglcontext,
			target, (EGLClientBuffer)(uintptr_t)name, attributes);
	if (image == EGL_NO_IMAGE)
		err("segl: imagemesa image of %s %d error %#x",
			(type == GL_TEXTURE)? "texture" : "renderbuffer", name, eglGetError());
	return image;
}

static int _egl_export_setbuffer(void *arg, GLBuffer_t *buffer)
{
	EGLExportImageMesa_t *ctx = (EGLExportImageMesa_t *)arg;
	const EGLProg_ops_t *engine = segl_engine(ctx->egl);

	GL_Buffer_t *glbuffer = ctx->out;
	if (engine->setoutput)
	{
		glbuffer = engine->buffer.create(segl_program(ctx->egl), "export", "out");
		if (glbuffer == NULL)
		{
			err("segl: imagemesa buffer %d error", buffer->id);
			return -1;
		}
		buffer->private = glbuffer;
	}
	EGLImage image = _egl_export_image(ctx, glbuffer);
	if (image == EGL_NO_IMAGE)
		return -1;

	int numplanes = 0;
	EGLint stride[5] = {0};
	EGLint offset[5] = {0};
	int fourcc = ctx->config->parent.fourcc;
	int dma_buf[5] = {0};
	uint64_t modifiers[4] = {0};

	eglExportDMABUFImageQueryMESA(ctx->egldisplay, image,
								&fourcc, &numplanes, &modifiers[0]);
	if (numplanes < 5)
	{
		eglExportDMABUFImageMESA(ctx->egldisplay, image, &dma_buf[0], &stride[0], &offset[0]);
	}
	if (ctx->config->parent.fourcc && ctx->config->parent.fourcc != fourcc)
	{
		uint32_t orig = 0;
		while ((fourcc = fastvideo_fourccmatching(fourcc, &orig)) && ctx->config->parent.fourcc != fourcc)
		if (fourcc == 0)
		{
			err("segl: requests %.4s, obtains %.4s", (char *)&ctx->config->parent.fourcc, (char *)&fourcc);
			return -1;
		}
	}

	eglDestroyImageKHR(ctx->egldisplay, image);
	uint64_t modifier = modifiers[0];
	dbg("segl: export format modifier %.4s, %#"PRIx64"", (char *)&fourcc, modifier);
	if (modifier == DRM_FORMAT_MOD_INVALID)
	{
		warn("segl: export format modifier unknown");
		modifier = ctx->config->parent.modifiers;
	}
	if (((modifier < sizeof(uint32_t)) > sizeof(uint32_t)) != ctx->config->parent.modifiers)
	{
		err("segl: export format modifier %#"PRIx64" differs from configuration %#"PRIx64"",
			modifier, ctx->config->parent.modifiers);
		for (int j = 0; j < numplanes && j < 5; j++)
			if (dma_buf[j] > 0)
				close(dma_buf[j]);
		return -1;
	}
	buffer->modifiers = modifier;

	uint32_t size = stride[0] * ctx->config->parent.height;
	if (!buffer->size)
		buffer->size = size;
	if (buffer->size != size)
		err("segl: export image size different %u instead of %u (pitch %d x %u lines, %u bytes per pixel)",
			size, buffer->size, stride[0], ctx->config->parent.height, buffer->pitch);
	buffer->pitch = stride[0];
	buffer->dma_fd = dma_buf[0];
	buffer->offset = offset[0];
	buffer->fourcc = fourcc;
	return 0;
}

static int _egl_export_submit(void *arg, GLBuffer_t *buffer)
{
	EGLExportImageMesa_t *ctx = (EGLExportImageMesa_t *)arg;
	const EGLProg_ops_t *engine = segl_engine(ctx->egl);
	if (engine->setoutput == NULL)
		return 0;
	GL_Buffer_t *glbuffer = ctx->out;
	if (buffer && buffer->private)
		glbuffer = buffer->private;
	engine->setoutput(segl_program(ctx->egl), glbuffer);
	return 0;
}

static int _egl_export_flush(void *arg, GLBuffer_t *buffer)
{
	return 0;
}

static int _egl_export_releasebuffer(void *arg, GLBuffer_t *buffer)
{
	return 0;
}

static int _egl_export_fd(void *arg)
{
	return -1;
}

static void _egl_export_destroy(void *arg)
{
	EGLExportImageMesa_t *ctx = (EGLExportImageMesa_t *)arg;
	const EGLProg_ops_t *engine = segl_engine(ctx->egl);
	if (ctx->out)
		engine->buffer.destroy(ctx->out);
	free(ctx);
}

EGLExport_t export_imagemesa =
{
	.name = "imagemesa",
	.create = _egl_export_create,
	.out = _egl_export_out,
	.fd = _egl_export_fd,
	.setbuffer = _egl_export_setbuffer,
	.submit = _egl_export_submit,
	.releasebuffer = _egl_export_releasebuffer,
	.flush = _egl_export_flush,
	.destroy = _egl_export_destroy,
};

#include <dlfcn.h>

static void __attribute__ ((constructor)) segl_init()
{
	_egl_initprototypes();
	segl_export_append_t _segl_export_append;
	void *hdl = dlopen(NULL, RTLD_NOW);
	_segl_export_append = dlsym(hdl, "segl_export_append");
	if (_segl_export_append)
	{
		_segl_export_append(&export_imagemesa);
	}
}
