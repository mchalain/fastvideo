#include <stdlib.h>
#include <string.h>

#ifdef HAVE_GLESV2
# include <GLES2/gl2.h>
#else
# include <GL/gl.h>
#endif
#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "log.h"
#include "segl.h"

#ifndef TRUE
#define TRUE GL_TRUE
#define FALSE GL_FALSE
#endif

#define EXPORT_RENDER 1

typedef struct SEGLNative_ctx_s SEGLNative_ctx_t;
struct SEGLNative_ctx_s
{
	EGLConfig_t *config;
	EGLDisplay display;
};

static void *native_create(EGLConfig_t *config)
{
	if (!_egl_hasextension(EGL_NO_DISPLAY, "EGL_EXT_platform_base"))
		return NULL;
	if (!_egl_hasextension(EGL_NO_DISPLAY, "EGL_MESA_platform_surfaceless"))
		return NULL;
	SEGLNative_ctx_t *ctx = calloc(1, sizeof(*ctx));
	ctx->config = config;
	return ctx;
}

static EGLDeviceEXT _native_device(const char *path)
{
#if defined(EGL_EXT_device_enumeration) && defined(EGL_EXT_device_query)
	if (!_egl_hasextension(EGL_NO_DISPLAY, "EGL_EXT_device_enumeration") ||
		!_egl_hasextension(EGL_NO_DISPLAY, "EGL_EXT_platform_device"))
	{
		warn("segl: EGL device enumeration not available");
		return EGL_NO_DEVICE_EXT;
	}
	PFNEGLQUERYDEVICESEXTPROC queryDevices = (void *) eglGetProcAddress("eglQueryDevicesEXT");
	PFNEGLQUERYDEVICESTRINGEXTPROC queryDeviceString = (void *) eglGetProcAddress("eglQueryDeviceStringEXT");
	if (queryDevices == NULL || queryDeviceString == NULL)
		return EGL_NO_DEVICE_EXT;
	EGLDeviceEXT devices[16];
	EGLint ndevices = 0;
	if (!queryDevices(sizeof(devices) / sizeof(*devices), devices, &ndevices))
		return EGL_NO_DEVICE_EXT;
	for (int i = 0; i < ndevices; i++)
	{
		const char *nodes[] = {
			queryDeviceString(devices[i], EGL_DRM_DEVICE_FILE_EXT),
#ifdef EGL_DRM_RENDER_NODE_FILE_EXT
			queryDeviceString(devices[i], EGL_DRM_RENDER_NODE_FILE_EXT),
#endif
		};
		for (int j = 0; j < sizeof(nodes) / sizeof(*nodes); j++)
		{
			if (nodes[j] && !strcmp(nodes[j], path))
				return devices[i];
		}
	}
#endif
	return EGL_NO_DEVICE_EXT;
}

static EGLDisplay native_display(void *native_ctx)
{
	SEGLNative_ctx_t *ctx = (SEGLNative_ctx_t *)native_ctx;
	//PFNEGLGETPLATFORMDISPLAYEXTPROC eglGetPlatformDisplay = (void *) eglGetProcAddress("eglGetPlatformDisplayEXT");
	if ( ctx->display == 0 && ctx->config->device)
	{
		EGLDeviceEXT device = _native_device(ctx->config->device);
		if (device != EGL_NO_DEVICE_EXT)
			ctx->display = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, device, NULL);
		if (ctx->display == EGL_NO_DISPLAY)
			warn("segl: offscreen device %s not found (%#x)", ctx->config->device, eglGetError());
		else
			dbg("segl: offscreen from %s", ctx->config->device);
	}
	if (ctx->display == 0)
	{
		ctx->display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
		dbg("segl: offscreen");
	}
	return ctx->display;
}

static const EGLint g_attributes[] = {
	EGL_RED_SIZE, 8,
	EGL_GREEN_SIZE, 8,
	EGL_BLUE_SIZE, 8,
	EGL_ALPHA_SIZE, 8,
	//EGL_DEPTH_SIZE, 16, // DEPTH management in useless for this application
	EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
	EGL_COLOR_BUFFER_TYPE, EGL_RGB_BUFFER,
	EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
	EGL_NONE
};

static const GLint *native_attributes(void *native_ctx)
{
	return g_attributes;
}

static int native_fd(void *native_ctx)
{
	return -1;
}

static int native_flush(void *native_ctx)
{
	return 0;
}

static int native_sync(void *native_ctx)
{
	return 0;
}

static EGLSurface native_surface(void *native_ctx, EGLConfig eglConfig)
{
	SEGLNative_ctx_t *ctx = (SEGLNative_ctx_t *)native_ctx;
	EGLConfig_t *config = ctx->config;
	EGLint texture_format = EGL_NO_TEXTURE;
	EGLint texturergb = 0;
	EGLint texturergba = 0;
	eglGetConfigAttrib(native_display(ctx), eglConfig, EGL_BIND_TO_TEXTURE_RGB, &texturergb);
	eglGetConfigAttrib(native_display(ctx), eglConfig, EGL_BIND_TO_TEXTURE_RGBA, &texturergba);
	if (texturergb)
		texture_format = EGL_TEXTURE_RGB;
	else if (texturergba)
		texture_format = EGL_TEXTURE_RGBA;
	warn("segl: surface on pbuffer");
	EGLint attribs[] = {
		EGL_WIDTH, config->transfer.width,
		EGL_HEIGHT, config->transfer.height,
		/// the texture attributes are only allowed if the config may be bound
		EGL_TEXTURE_FORMAT, texture_format,
		EGL_TEXTURE_TARGET, EGL_TEXTURE_2D,
		//EGL_LARGEST_PBUFFER, EGL_TRUE, // no visible change
		EGL_NONE,
	};
	if (texture_format == EGL_NO_TEXTURE)
		attribs[4] = EGL_NONE;

	EGLSurface eglSurface = eglCreatePbufferSurface(native_display(ctx), eglConfig, attribs);
	return eglSurface;
}

static void native_destroy(void *native_ctx)
{
	free(native_ctx);
}

EGLNative_t eglnative_offscreen =
{
	.name = "offscreen",
#ifdef SEGL_INFLIGHT
	.inflight = -1,
#endif
	.create = native_create,
	.display = native_display,
	.attributes = native_attributes,
	.surface = native_surface,
	.fd = native_fd,
	.flush = native_flush,
	.sync = native_sync,
	.destroy = native_destroy,
};

#include <dlfcn.h>

static void __attribute__ ((constructor)) segl_init()
{
	segl_native_append_t _segl_native_append;
	void *hdl = dlopen(NULL, RTLD_NOW);
	_segl_native_append = dlsym(hdl, "segl_native_append");
	if (_segl_native_append)
	{
		_segl_native_append(&eglnative_offscreen);
	}
}
