#include <string.h>
#include <time.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include "segl.h"
#include "segl_engine.h"
#include "log.h"

#ifndef GL_OES_EGL_image
#error "this version of GLES doesn't support EGL Image"
#endif

#define segl_dbg(...)

#define GLES2_ENABLE_DEBUGMESSAGES 1
/// the program running may use "DrawElements" or "DrawArrays". The both have the same performances
#define GLES2_DRAWELEMENTS 0

struct GL_Buffer_s
{
	const char *name;
	GLint unit;
	GLint loc;
	EGLImageKHR image;
	GLuint fbo;
	GLuint texture;
	GLenum textype;
	EGLint egltarget;
};

static GLProgram_Uniform_t * _glprog_uniform_create(void *setting);
static int _glprog_uniform_size(GLProgram_Uniform_t *uniform);
static int _glprog_uniform_setvalue(GLProgram_Uniform_t *uniform, GLProgram_t *program, json_t *jvalue);
static void _glprog_uniform_destroy(GLProgram_Uniform_t *uniform);

static EGLProg_ops_t _gles2_ops;

typedef struct GLProgram_s GLProgram_t;
struct GLProgram_s
{
	int index;
	GLProgram_t *list;
	GLProgram_t *next;
	EGLConfig_Program_t *config;
	GLuint ID;
	GLuint vertexArrayID;
	GLuint vertexBufferObject[3];
	int lasttextureid;
	GL_Buffer_t *out;
	/// size of the input texture
	uint32_t width;
	uint32_t height;
	/// size of the drawn image
	EGLint outwidth;
	EGLint outheight;
	uint32_t fourcc;
	void *controls_data;
	GLProgram_Uniform_t *controls;
};

const GLchar _defaultname[] = "display";
const GLchar _defaulttexturename[] = "vTexture";
static const char _segldir[] = "/tmp/fastvideo.segl";

//#define GLSLV300

#ifdef GLSLV300
static const GLchar _defaultvertex[] = "#version 300 es \n\
layout(location = 0) in vec3 vPosition;\n\
out vec2 texUV;\n\
\n\
void main (void)\n\
{\n\
	gl_Position = vec4(vPosition, 1);\n\
	texUV = (vec2(0.5, 0.5) - vPosition.xy / 2.0);\n\
}\n\
";
static const GLchar _defaultfragment[] = "#version 300 es\n\
precision mediump float;\n\
uniform sampler2D vTexture;\n\
in vec2 texUV;\n\
out vec4 fragColor;\n\
\n\
void main() {\n\
	fragColor = texture(vTexture, texUV);\n\
}\n\
";
#else
static const GLchar _defaultvertex[] = ""
"\n""attribute vec3 vPosition;"
"\n""varying vec2 texUV;"
"\n"
"\n""void main (void)"
"\n""{"
"\n""	texUV = vec2(0.5 - vPosition.x / 2.0, 0.5 - vPosition.y / 2.0);"
"\n""	gl_Position = vec4(vPosition,1.);"
"\n""}"
"\n";
static const GLchar _defaultfragment[] = ""
"\n""#extension GL_OES_EGL_image_external : require"
"\n""precision mediump float;"
"\n""uniform samplerExternalOES vTexture;"
"\n""varying vec2 texUV;"
"\n"
"\n""void main() {"
"\n""	gl_FragColor = texture2D(vTexture, texUV);"
"\n""}"
"\n";
#endif

#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES GL_TEXTURE_2D;
#endif

#ifndef EGL_EGLEXT_PROTOTYPES
static PFNGLDEBUGMESSAGECALLBACKKHRPROC glDebugMessageCallbackKHR = NULL;
static PFNGLDEBUGMESSAGECONTROLKHRPROC glDebugMessageControlKHR = NULL;
static PFNGLBINDVERTEXARRAYOESPROC glBindVertexArrayOES = NULL;
static PFNGLGENVERTEXARRAYSOESPROC glGenVertexArraysOES = NULL;
#ifdef EGL_KHR_image
static PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR = NULL;
#endif
#if defined(GL_OES_EGL_image)
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES = NULL;
static PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC glEGLImageTargetRenderbufferStorageOES = NULL;
#endif
static int _egl_initprototypes(void)
{
	glGenVertexArraysOES = (void *) eglGetProcAddress("glGenVertexArraysOES");
	if(glGenVertexArraysOES == NULL)
	{
		return -1;
	}
	glBindVertexArrayOES = (void *) eglGetProcAddress("glBindVertexArrayOES");
	if(glBindVertexArrayOES == NULL)
	{
		return -1;
	}
#ifdef DEBUG
	glDebugMessageCallbackKHR = (void *) eglGetProcAddress("glDebugMessageCallbackKHR");
	glDebugMessageControlKHR = (void *) eglGetProcAddress("glDebugMessageControlKHR");
#endif
#if defined(GL_OES_EGL_image)
	glEGLImageTargetTexture2DOES = (void *) eglGetProcAddress("glEGLImageTargetTexture2DOES");
	if(glEGLImageTargetTexture2DOES == NULL)
	{
		return -1;
	}
	glEGLImageTargetRenderbufferStorageOES = (void *) eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES");
	if(glEGLImageTargetRenderbufferStorageOES == NULL)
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
#endif
	return 0;
}
#else
#define _egl_initprototypes(...)
#endif

static GL_Buffer_t *gltexture_create(GLProgram_t *program, const char *name, const char *src);
static void gltexture_attach(GL_Buffer_t *glbuffer, EGLImageKHR image);
static void gltexture_attachbuffer(GL_Buffer_t *glbuffer, uint32_t width, uint32_t height, uint32_t fourcc, void *mem);
static GLuint gltexture_id(GL_Buffer_t *glbuffer);
static void gltexture_destroy(GL_Buffer_t *glbuffer);

static FourccFormat_t _FourccFormats[] =
{
	{ .fourcc = FOURCC_RGBA, .internal = GL_RGBA8_OES, .full = GL_RGBA, .data = GL_UNSIGNED_BYTE       , .nplanes = 1, .stride_factor={sizeof(uint32_t),0,0,0}},
	{ .fourcc = FOURCC_AB24, .internal = GL_RGBA8_OES, .full = GL_RGBA, .data = GL_UNSIGNED_BYTE       , .nplanes = 1, .stride_factor={sizeof(uint32_t),0,0,0}},
	{ .fourcc = FOURCC_XB24, .internal = GL_RGBA8_OES, .full = GL_RGBA, .data = GL_UNSIGNED_BYTE       , .nplanes = 1, .stride_factor={sizeof(uint32_t),0,0,0}},
	{ .fourcc = FOURCC_AR24, .internal = GL_RGBA8_OES, .full = GL_RGBA, .data = GL_UNSIGNED_BYTE       , .nplanes = 1, .stride_factor={sizeof(uint32_t),0,0,0}},
	{ .fourcc = FOURCC_XR24, .internal = GL_RGBA8_OES, .full = GL_RGBA, .data = GL_UNSIGNED_BYTE       , .nplanes = 1, .stride_factor={sizeof(uint32_t),0,0,0}},
	{ .fourcc = FOURCC_RGB3, .internal = GL_RGB,       .full = GL_RGB,  .data = GL_UNSIGNED_BYTE       , .nplanes = 1, .stride_factor={sizeof(uint8_t)*3,0,0,0}},
	{ .fourcc = 0,         .internal = GL_RGBA32F_EXT, .full = GL_RGBA, .data = GL_FLOAT               , .nplanes = 1, .stride_factor={sizeof(float) ,0,0,0}},
	{ .fourcc = FOURCC_RGBP, .internal = GL_RGB565   , .full = GL_RGB , .data = GL_UNSIGNED_SHORT_5_6_5, .nplanes = 1, .stride_factor={sizeof(uint16_t),0,0,0}},
	{ .fourcc = FOURCC_RG16, .internal = GL_RGB565   , .full = GL_RGB , .data = GL_UNSIGNED_SHORT_5_6_5, .nplanes = 1, .stride_factor={sizeof(uint16_t),0,0,0}},
	{ .fourcc = FOURCC_R8  , .internal = GL_R8_EXT   , .full = GL_RED_EXT, .data = GL_UNSIGNED_BYTE    , .nplanes = 1, .stride_factor={sizeof(uint8_t) ,0,0,0}},
	{ .fourcc = FOURCC_NV12, .internal = GL_R8_EXT   , .full = GL_RED_EXT, .data = GL_UNSIGNED_BYTE    , .nplanes = 1, .stride_factor={sizeof(uint8_t) ,0,0,0}},
//	{ .fourcc = FOURCC_NV12, .internal = GL_LUMINANCE8_OES, .full = GL_LUMINANCE, .data = GL_UNSIGNED_BYTE , .nplanes = 1, .stride_factor={sizeof(uint8_t),0,0,0}},
	{ .fourcc = FOURCC_YUYV, .internal = GL_RGBA     , .full = GL_RGBA, .data = GL_UNSIGNED_BYTE       , .nplanes = 1, .stride_factor={sizeof(uint32_t),0,0,0}},
};

const FourccFormat_t *fourcc_getformat(uint32_t fourcc)
{
	FourccFormat_t *format = NULL;
	for (int i = 0; i < sizeof(_FourccFormats)/sizeof(*_FourccFormats); i++)
	{
		format = &_FourccFormats[i];
		if (format->fourcc == fourcc)
			break;
	}
	return format;
}

static void display_log(GLuint instance)
{
	GLint logSize = 0;
	GLchar* log = NULL;

	if (glIsShader(instance))
		glGetShaderiv(instance, GL_INFO_LOG_LENGTH, &logSize);
	else
		glGetProgramiv(instance, GL_INFO_LOG_LENGTH, &logSize);
	if (!logSize)
	{
		err("segl: no log");
		return;
	}
	log = (GLchar*)malloc(logSize);
	if ( log == NULL )
	{
		err("segl: Log memory allocation error %m");
		return;
	}
	if (glIsShader(instance))
		glGetShaderInfoLog(instance, logSize, NULL, log);
	else
		glGetProgramInfoLog(instance, logSize, NULL, log);
	err("%s",log);
	free(log);
}

static GLint getFileSize(FILE* const pFile)
{
	GLint length = 0;

	fseek(pFile,0,SEEK_END);
	length = ftell(pFile);
	fseek(pFile,0,SEEK_SET);

	return length;
}


static GLint readFile(const char* fileName, char** fileContent)
{
	FILE* pFile = NULL;
	GLint fileSize = 0;

	pFile = fopen(fileName, "r");
	if ( pFile == NULL )
	{
		err("segl: shader file '%s' opening error %m",fileName);
		return 0;
	}

	fileSize = getFileSize(pFile);

	*fileContent = (char*)malloc(fileSize + 1);
	if ( *fileContent == NULL )
	{
		err("segl: shader file loading memory allocation error %m");
		return 0;
	}

	if (fread(*fileContent, fileSize, 1, pFile) < 0)
	{
		fclose(pFile);
		err("File loading error %m");
	}
	(*fileContent)[fileSize] = '\0';

	fclose(pFile);

	return fileSize;
}

static void deleteShader(GLuint programID, GLuint fragmentID, GLuint vertexID)
{
	if (programID)
	{
		glUseProgram(0);

		glDetachShader(programID, fragmentID);
		glDetachShader(programID, vertexID);

		glDeleteProgram(programID);
	}
	if (fragmentID)
		glDeleteShader(fragmentID);
	if (vertexID)
		glDeleteShader(vertexID);
}

static GLuint loadShader(GLenum shadertype, const char *shaderfile, const char *defaultshader)
{
	const GLchar* shaderSource = NULL;
	GLchar* shaderSourceDyn = NULL;
	GLuint shaderID = glCreateShader(shadertype);
	if (shaderID == 0)
		return 0;

	GLint shaderSize = 0;
	if (shaderfile)
	{
		shaderSize = readFile(shaderfile, &shaderSourceDyn);
		if (shaderSourceDyn == NULL)
			return 0;
		shaderSource = shaderSourceDyn;
		warn("segl: load dynamic shader %s", shaderfile);
		segl_dbg("segl: load dynamic shader:\n%s<=", shaderSource);
	}
	else
	{
		shaderSource = defaultshader;
		shaderSize = strlen(shaderSource);
		if (shaderSource == NULL)
			return 0;
		segl_dbg("load default shader:\n%s", shaderSource);
	}
	glShaderSource(shaderID, 1, (const GLchar**)(&shaderSource), &shaderSize);
	glCompileShader(shaderID);
	GLint compilationStatus = 0;
	if (shaderSourceDyn)
		free(shaderSourceDyn);

	glGetShaderiv(shaderID, GL_COMPILE_STATUS, &compilationStatus);
	if ( compilationStatus != GL_TRUE )
	{
		display_log(shaderID);
		return 0;
	}

	return shaderID;
}

static GLuint loadShaders(GLenum shadertype, const char *shaderfiles[MAX_SHADERS])
{
	GLuint shaderID = glCreateShader(shadertype);
	if (shaderID == 0)
		return 0;

	GLint nbShaderSources = 0;
	GLchar* shaderSources[MAX_SHADERS] = {0};
	GLint shaderSizes[MAX_SHADERS] = {0};

	for (int i = 0; i < MAX_SHADERS && shaderfiles[i]; i++)
	{
		shaderSizes[i] = readFile(shaderfiles[i], &shaderSources[i]);
		if (shaderSources[i] == NULL)
		{
			err("segl: shader %s not loaded", shaderfiles[i]);
			break;
		}
		warn("segl: load dynamic shader %s", shaderfiles[i]);
		segl_dbg("segl: load dynamic shader:\n%s<=", shaderSources[i]);
		nbShaderSources++;
	}
	glShaderSource(shaderID, nbShaderSources, (const char *const*)shaderSources, shaderSizes);
	glCompileShader(shaderID);
	GLint compilationStatus = 0;
	for (int i = 0; i < MAX_SHADERS && shaderSources[i]; i++)
	{
		free(shaderSources[i]);
	}
	glGetShaderiv(shaderID, GL_COMPILE_STATUS, &compilationStatus);
	if ( compilationStatus != GL_TRUE )
	{
		display_log(shaderID);
		return 0;
	}
	return shaderID;
}

static GLuint buildProgramm(const char *vertex, const char *fragments[MAX_SHADERS])
{
	GLint programState = 0;

	GLuint vertexID = loadShader(GL_VERTEX_SHADER, vertex, _defaultvertex);
	if ( vertexID == 0)
	{
		err("segl: vertex shader compilation error");
		return 0;
	}

	GLuint fragmentID = 0;
	if (fragments == NULL)
		fragmentID = loadShader(GL_FRAGMENT_SHADER, NULL, _defaultfragment);
	else if (fragments[1] == NULL)
		fragmentID = loadShader(GL_FRAGMENT_SHADER, fragments[0], _defaultfragment);
	else
		fragmentID = loadShaders(GL_FRAGMENT_SHADER, fragments);
	if (fragmentID == 0)
	{
		err("segl: fragment shader compilation error");
		deleteShader(0, vertexID, 0);
		return 0;
	}

	GLuint programID = glCreateProgram();
	if (programID == 0)
	{
		err("");
		return 0;
	}

	glAttachShader(programID, vertexID);
	glAttachShader(programID, fragmentID);

	glLinkProgram(programID);

	glGetProgramiv(programID , GL_LINK_STATUS  , &programState);
	if ( programState != GL_TRUE)
	{
		display_log(programID);
		deleteShader(programID, fragmentID, vertexID);
		return 0;
	}

    glDetachShader(programID, vertexID);
    glDetachShader(programID, fragmentID);

	glDeleteShader(vertexID);
	glDeleteShader(fragmentID);

	return programID;
}

static GLProgram_t *_glprog_create_controler(EGLConfig_Program_t *config, uint32_t width, uint32_t height)
{
	void *uniform_data = NULL;
	if (config)
	{
		size_t size = 0;
		for (GLProgram_Uniform_t *uniform = config->controls; uniform; uniform = uniform->next)
		{
			int usize = _glprog_uniform_size(uniform);
			if (usize > 0)
				size += usize;
		}
		if (size > 0)
		{
			uniform_data = fastcontrols_create(_segldir, config->name, size);
		}
		off_t offset = 0;
		for (GLProgram_Uniform_t *uniform = config->controls; uniform_data && uniform && offset < size; uniform = uniform->next)
		{
			int size = _glprog_uniform_size(uniform);
			if (size > 0)
			{
				uniform->value = uniform_data + offset;
				uniform->type |= Uniform_SHARED_e;
				offset += size;
			}
		}
	}
	GLProgram_t *program = calloc(1, sizeof(*program));
	program->config = config;
	program->controls_data = uniform_data;
	if (config)
		program->controls = config->controls;

	program->width = width;
	program->height = height;
	return program;
}

static GLProgram_t *glprog_create_controler(EGLConfig_Program_t *config, uint32_t width, uint32_t height)
{
	GLProgram_t *program = _glprog_create_controler(config, width, height);
	if (config && config->next)
	{
		program->next = glprog_create_controler(config->next, width, height);
	}
	return program;
}

#ifdef DEBUG
void _glprog_messagecb( GLenum source, GLenum type, GLuint id, GLenum severity,
                 GLsizei length, const GLchar* message, const void* userParam)
{
  err("segl: gles2 error (%u) %s type = 0x%x, severity = 0x%x, message = %s from %#x",
			id,( type == GL_DEBUG_TYPE_ERROR_KHR ? "** GL ERROR **" : "" ),
			type, severity, message, source);
}
#endif

static GLProgram_t *glprog_create(EGLConfig_Program_t *config, uint32_t width, uint32_t height)
{
	static int index = 1;
	GLuint programID = 0;
	warn("segl: GPU %s %s", glGetString(GL_VENDOR), glGetString(GL_RENDERER));
	warn("segl: %s", glGetString(GL_VERSION));
	warn("segl: %s", glGetString(GL_SHADING_LANGUAGE_VERSION));
	if (config)
		programID = buildProgramm(config->vertex, config->fragments);
	else
		programID = buildProgramm(NULL, NULL);
	if (!programID)
	{
		return NULL;
	}

	GLProgram_t *program = _glprog_create_controler(config, width, height);
	if (! program)
		return NULL;
	program->ID = programID;

	glEnable(GL_TEXTURE_EXTERNAL_OES);

	glViewport(0, 0, width, height);
	glUseProgram(program->ID);

	glGenVertexArraysOES(1, &program->vertexArrayID);
	glBindVertexArrayOES(program->vertexArrayID);

	glGenBuffers(1, program->vertexBufferObject);

	GLfloat vertices[] = {
		-1.0f,  1.0f,  0.0f, // top left
		-1.0f, -1.0f,  0.0f, // bottom left
		 1.0f,  1.0f,  0.0f, // top right
		 1.0f, -1.0f,  0.0f, // bottom right
	};
	glBindBuffer(GL_ARRAY_BUFFER, program->vertexBufferObject[0]);
	glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
	GLint pos = glGetAttribLocation(program->ID, "vPosition");
	glEnableVertexAttribArray(pos);
	glVertexAttribPointer(pos, 3, GL_FLOAT, GL_FALSE, 0, 0);

	GLuint resolutionID = glGetUniformLocation(program->ID, "vResolution");
	glUniform4f(resolutionID, (GLfloat)program->width, (GLfloat)program->height, 1 / (GLfloat)program->width, 1 / (GLfloat)program->height);

	glBindVertexArrayOES(0);
	/// keep always GL_TEXTURE0 (texture unit) available for camera
	program->lasttextureid = 1;
	program->index = index++;
	program->list = program;
	if (config && config->next)
	{
		program->next = glprog_create(config->next, width, height);
		for (GLProgram_t *it = program->next; it != NULL; it = it->next)
			it->list = program->list;
	}
#if GLES2_ENABLE_DEBUGMESSAGES && defined(DEBUG)
	/// disable traces about the copy from dma_buf linear to tiled memory of the GPU
	unsigned int ids[1] = {1};
	glDebugMessageControlKHR(GL_DEBUG_SOURCE_API_KHR, GL_DEBUG_TYPE_PERFORMANCE_KHR, GL_DONT_CARE, 1, ids, GL_FALSE);
	glEnable(GL_DEBUG_OUTPUT_KHR);
	glDebugMessageCallbackKHR(_glprog_messagecb, 0);
#endif

	return program;
}

static int _glbuffer_setframetexture(GLuint texture, GLenum textype, uint32_t width, uint32_t height)
{
	GLuint glerror = glGetError();
	glBindTexture(textype, texture);
	const FourccFormat_t *format = fourcc_getformat(FOURCC_XB24);
	glTexImage2D(textype, 0, format->internal, width, height, 0, format->full, format->data, NULL);
	glTexParameteri(textype, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(textype, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameterf(textype, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameterf(textype, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glerror = glGetError();
	if (glerror)
	{
		err ("segl: Texturebuffer error %#x", glerror);
		return -1;
	}

	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, textype, texture, 0);
	/* Sanity check. */
	GLint ret = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if (ret != GL_FRAMEBUFFER_COMPLETE)
	{
		return -1;
	}
	return 0;
}

static void _glprog_surfacesize(GLProgram_t *program)
{
	EGLDisplay display = eglGetCurrentDisplay();
	EGLSurface surface = eglGetCurrentSurface(EGL_DRAW);
	if (surface == EGL_NO_SURFACE ||
		!eglQuerySurface(display, surface, EGL_WIDTH, &program->outwidth) ||
		!eglQuerySurface(display, surface, EGL_HEIGHT, &program->outheight) ||
		program->outwidth <= 0 || program->outheight <= 0)
	{
		program->outwidth = program->width;
		program->outheight = program->height;
	}
	dbg("segl: %s draws into %dx%d", program->config?program->config->name:"", program->outwidth, program->outheight);
}

static GL_Buffer_t *_glbuffer_createout(GLProgram_t *program, const char *name)
{
	uint32_t width = program->width;
	uint32_t height = program->height;
	if (program->outwidth)
	{
		width = program->outwidth;
		height = program->outheight;
	}
	GLenum textype = GL_TEXTURE_2D;
	GLuint fbo;
	GLuint texture = 0;

	GLuint glerror = glGetError();
	glGenFramebuffers(1, &fbo);
	glGenTextures(1, &texture);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	if (_glbuffer_setframetexture(texture, textype, width, height))
	{
		err("segl: buffer %s out buffer error", name);
		return NULL;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	GL_Buffer_t *out = calloc(1, sizeof(*out));
	out->fbo = fbo;
	out->texture = texture;
	out->textype = textype;
	out->egltarget = EGL_GL_TEXTURE_2D;
	out->name = _defaultname;
	if (name)
		out->name = name;
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	return out;
}

static int glprog_outtexture(GLProgram_t *program, GLenum textype)
{
	program->out = _glbuffer_createout(program, program->config->name);
	if (program->out == NULL)
		return -1;
	return 0;
}

static void glprog_setoutput(GLProgram_t *program, GL_Buffer_t *out)
{
	while (program->next)
		program = program->next;
	program->out = out;
}

static int glprog_setup(GLProgram_t *program, GL_Buffer_t *out)
{
	if (program->next)
	{
		if (glprog_outtexture(program, GL_TEXTURE_2D))
			return -1;
		return glprog_setup(program->next, out);
	}
	if (out)
	{
		program->out = out;
	}
	return 0;
}

static GL_Buffer_t *gltexture_create(GLProgram_t *program, const char *name, const char *src)
{
	GLenum textype = GL_TEXTURE_2D;
	int id = 0;
	if (! strcmp("camera", src))
	{
		textype = GL_TEXTURE_EXTERNAL_OES;
		id = 0;
	}
	else if (! strcmp("out", src))
	{
		GLProgram_t *last = program;
		while (last->next)
			last = last->next;
		if (last->outwidth == 0)
			_glprog_surfacesize(last);
		return _glbuffer_createout(last, name);
	}
	else
		id = program->lasttextureid++;
	GLuint texture = 0;
	glBindVertexArrayOES(program->vertexArrayID);
	glActiveTexture(GL_TEXTURE0 + id);
	glGenTextures(1, &texture);

	glBindTexture(textype, texture);

	glTexParameteri(textype, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(textype, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	/// GL_LINEAR may request the building of "Shadow Texture".
	/// This issue depends on the driver and it's not present with GLES3
	glTexParameteri(textype, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(textype, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	GL_Buffer_t *glbuffer = calloc(1, sizeof(*glbuffer));
	glbuffer->texture = texture;
	glbuffer->textype = textype;

	glbuffer->name = name;
	if (program->config && program->config->input.name && textype == GL_TEXTURE_EXTERNAL_OES)
		glbuffer->name = program->config->input.name;
	glbuffer->loc = glGetUniformLocation(program->ID, glbuffer->name);
	glbuffer->unit = id;
	glUniform1i(glbuffer->loc, glbuffer->unit);

	glBindVertexArrayOES(0);
	return glbuffer;
}

static GL_Buffer_t *gltexture_loadTGA(GLProgram_t *program, const char *name, const char *fileName)
{
	char *buffer = NULL;
	FILE *f = NULL;
	unsigned char tgaheader[12];
	unsigned char attributes[6];
	unsigned int imagesize;

	f = fopen(fileName, "rb");
	if(f == NULL)
	{
		return NULL;
	}

	if(fread(&tgaheader, sizeof(tgaheader), 1, f) == 0)
	{
		fclose(f);
		return NULL;
	}

	if(fread(attributes, sizeof(attributes), 1, f) == 0)
	{
		fclose(f);
		return 0;
	}

	GLuint width = 0;
	width = attributes[1] * 256 + attributes[0];
	GLuint height = 0;
	height = attributes[3] * 256 + attributes[2];
	GLuint depth = attributes[4];
	imagesize = depth / 8 * width * height;
	buffer = malloc(imagesize);
	if (buffer == NULL)
	{
		err("segl: file allocation error %m");
		fclose(f);
		return 0;
	}

	if(fread(buffer, 1, imagesize, f) != imagesize)
	{
		err("segl: file reading error %m");
		free(buffer);
		fclose(f);
		return NULL;
	}
	fclose(f);

	GL_Buffer_t *glbuffer = NULL;
	glbuffer = gltexture_create(program, name, "file");
	if (glbuffer == NULL)
	{
		err("segl: texture creation error %m");
		free(buffer);
		return NULL;
	}
	uint32_t fourcc = FOURCC_AB24;
	if (depth == 24)
		fourcc = FOURCC_RGB3;
	glBindVertexArrayOES(program->vertexArrayID);
	gltexture_attachbuffer(glbuffer, width, height, fourcc, buffer);
	glBindVertexArrayOES(0);
	free(buffer);
	return glbuffer;
}

static void gltexture_attach(GL_Buffer_t *glbuffer, EGLImageKHR image)
{
	glEGLImageTargetTexture2DOES(glbuffer->textype, image);
}

static void gltexture_attachbuffer(GL_Buffer_t *glbuffer, uint32_t width, uint32_t height, uint32_t fourcc, void *mem)
{
	const FourccFormat_t *format = fourcc_getformat(fourcc);
	glTexImage2D(glbuffer->textype, 0, format->internal, width, height, 0, format->full, format->data, mem);
//	glTexStorage2D(GL_TEXTURE_2D, 1, format->internal, width, height);
}

static uint32_t gltexture_id(GL_Buffer_t *glbuffer)
{
	return glbuffer->texture;
}

static uint32_t gltexture_framebuffer(GL_Buffer_t *glbuffer)
{
	return glbuffer->fbo;
}

static void gltexture_destroy(GL_Buffer_t *glbuffer)
{
	if (glbuffer == NULL)
		return;
	if (glbuffer->fbo)
		glDeleteFramebuffers(1, &glbuffer->fbo);
	if (glbuffer->texture)
		glDeleteTextures(1, &glbuffer->texture);
	free(glbuffer);
}

static int _glprog_run(GLProgram_t *program, GL_Buffer_t *buffer, GLProgram_t *prevprog)
{
	GLenum error = 0;
	glUseProgram(program->ID);
	error = glGetError();

	if (program->out)
	{
		glBindFramebuffer(GL_FRAMEBUFFER, program->out->fbo);
        	GLenum error = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		if (error != GL_FRAMEBUFFER_COMPLETE)
			err("segl: framebuffer incomplet: %#xn", error);
		/// intermediate buffers have the input size, the output buffer the transfer size
		if (program->outwidth == 0)
		{
			program->outwidth = program->width;
			program->outheight = program->height;
		}
	}
	else if (program->outwidth == 0)
		_glprog_surfacesize(program);
	glViewport(0, 0, program->outwidth, program->outheight);
	glClear(GL_COLOR_BUFFER_BIT);

	/// this is the camera texture and should be GL_TEXTURE0
	glActiveTexture(GL_TEXTURE0 + buffer->unit);
	glBindTexture(buffer->textype, buffer->texture);
	glUniform1i(buffer->loc, buffer->unit);

	for (GLProgram_Uniform_t *uniform = program->controls; uniform; uniform = uniform->next)
	{
		glprog_setuniform(program, uniform);
	}

	glBindVertexArrayOES(program->vertexArrayID);
#if GLES2_DRAWELEMENTS
	GLshort indexBuffer[] = {
		0, 1, 2, 1, 2, 3
	};

	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, indexBuffer);
#else
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
#endif
	error = glGetError();
	if (error != GL_NO_ERROR)
		err("segl: %s running error %#x", program->config->name, error);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glBindTexture(buffer->textype, 0);
	if (program->next)
	{
		return _glprog_run(program->next, buffer, program);
	}
	return 0;
}

static int glprog_run(GLProgram_t *program, GL_Buffer_t *buffer)
{
	return _glprog_run(program, buffer, NULL);
}

static void glprog_flush(GLProgram_t *program)
{
	glFlush();
}

static void glprog_stop(GLProgram_t *program, GL_Buffer_t *buffer)
{
	glUseProgram(0);
	glBindTexture(buffer->textype, 0);
	glBindTexture(GL_TEXTURE_2D, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

int glprog_setuniform(GLProgram_t *program, GLProgram_Uniform_t *uniform)
{
	if (!uniform->loc)
		uniform->loc = glGetUniformLocation(program->ID, uniform->name);
	if (uniform->value == NULL &&
		_glprog_uniform_setvalue(uniform, program, json_object_get(uniform->config, "value")))
	{
		err("segl: uniform %s not set", uniform->name);
		return -1;
	}
	if (uniform->type & Uniform_FUNC_e)
	{
		switch (uniform->type & ~Uniform_FUNC_e)
		{
		case Uniform_FLOAT_e:
		{
			GLfloat (*func)(GLProgram_Uniform_t *uniform) = uniform->value;
			glUniform1f(uniform->loc, func(uniform));
		}
		break;
		case Uniform_MAT4_e:
		{
			GLfloat *(*func)(GLProgram_Uniform_t *uniform) = uniform->value;
			glUniformMatrix4fv(uniform->loc, 1, GL_FALSE, func(uniform));
		}
		break;
		break;
		default:
			err("segl: Uniform type invalid");
			return -1;
		}
	}
	else
	{
		switch (uniform->type & ~Uniform_SHARED_e)
		{
		case Uniform_FLOAT_e:
		{
			glUniform1f(uniform->loc, *(GLfloat*)uniform->value);
		}
		break;
		case Uniform_INT_e:
		{
			glUniform1i(uniform->loc, *(GLint*)uniform->value);
		}
		break;
		case Uniform_FVEC2_e:
		{
			glUniform2f(uniform->loc, ((GLfloat*)uniform->value)[0],
							((GLfloat*)uniform->value)[1]);
		}
		break;
		case Uniform_FVEC3_e:
		{
			glUniform3f(uniform->loc, ((GLfloat*)uniform->value)[0],
							((GLfloat*)uniform->value)[1],
							((GLfloat*)uniform->value)[2]);
		}
		break;
		case Uniform_FVEC4_e:
		{
			glUniform4f(uniform->loc, ((GLfloat*)uniform->value)[0],
							((GLfloat*)uniform->value)[1],
							((GLfloat*)uniform->value)[2],
							((GLfloat*)uniform->value)[3]);
		}
		break;
		case Uniform_IVEC2_e:
		{
			glUniform2i(uniform->loc, ((GLint*)uniform->value)[0],
							((GLint*)uniform->value)[1]);
		}
		break;
		case Uniform_IVEC3_e:
		{
			GLint loc = glGetUniformLocation(program->ID, uniform->name);
			glUniform3i(loc, ((GLint*)uniform->value)[0],
							((GLint*)uniform->value)[1],
							((GLint*)uniform->value)[2]);
		}
		break;
		case Uniform_IVEC4_e:
		{
			glUniform4i(uniform->loc, ((GLint*)uniform->value)[0],
							((GLint*)uniform->value)[1],
							((GLint*)uniform->value)[2],
							((GLint*)uniform->value)[3]);
		}
		break;
		case Uniform_MAT2_e:
		{
			glUniformMatrix2fv(uniform->loc, 1, GL_FALSE, uniform->value);
		}
		break;
		case Uniform_MAT3_e:
		{
			glUniformMatrix3fv(uniform->loc, 1, GL_FALSE, uniform->value);
		}
		break;
		case Uniform_MAT4_e:
		{
			glUniformMatrix4fv(uniform->loc, 1, GL_FALSE, uniform->value);
		}
		break;
		case Uniform_SAMPLER_e:
		{
			GL_Buffer_t *glbuffer = (GL_Buffer_t *)uniform->value;
			glActiveTexture(GL_TEXTURE0 + glbuffer->unit);
			glBindTexture(glbuffer->textype, glbuffer->texture);
			glUniform1i(glbuffer->loc, glbuffer->unit);
		}
		break;
		default:
			err("segl: Uniform type invalid");
			return -1;
		}
	}
	return 0;
}

static void glprog_destroy(GLProgram_t *program)
{
	if (program->next)
		glprog_destroy(program->next);
	if (program->next && program->out)
		gltexture_destroy(program->out);
	free(program->config);
	GLProgram_Uniform_t *next;
	for (GLProgram_Uniform_t *uniform = program->controls; uniform; uniform = next)
	{
		next = uniform->next;
		_glprog_uniform_destroy(uniform);
	}
	if (program->controls_data)
		fastcontrols_destroy(program->controls_data);
	free(program);
}

typedef GLfloat (*GLProgram_Uniform_func_t)(GLProgram_Uniform_t *uniform);
static GLfloat _time(GLProgram_Uniform_t *uniform)
{
	int t = time(NULL);
	int t0 = (int)(long)uniform->data;
	if (t0 == 0)
		uniform->data = (void*)(long)t;
	return (GLfloat)(t - t0);
}

static GLfloat _frame(GLProgram_Uniform_t *uniform)
{
	int f = (int)(long)uniform->data;
	uniform->data = (void*)(long)++f;
	return (GLfloat)f;
}

#ifdef HAVE_JANSSON
#include <jansson.h>

static FastVideoList_t *g_glprog_functions = NULL;

typedef void (*glprog_function_append_t)(GLProgram_Function_t *new);
void glprog_function_append(GLProgram_Function_t *new)
{
	g_glprog_functions = fastvideolist_append(g_glprog_functions, (void *)new);
}

GLProgram_Function_t *glprog_function_get(const char *name)
{
	GLProgram_Function_t *func = NULL;
	fastvideolist_reset(g_glprog_functions);
	for (func = fastvideolist_next(g_glprog_functions); func != NULL; func = fastvideolist_next(g_glprog_functions))
	{
		if (!strcmp(func->name, name))
			break;
	}
	return func;
}

static void _glprog_uniform_setarray(GLProgram_Uniform_t *uniform, json_t *jvalue, unsigned char nbentries, Uniform_Type_e type)
{
	if (!uniform->value && type == Uniform_FLOAT_e)
		uniform->value = calloc(nbentries, sizeof(GLfloat));
	if (!uniform->value && type == Uniform_INT_e)
		uniform->value = calloc(nbentries, sizeof(GLint));
	if (!uniform->value)
	{
		err("segl: %s memory allocation error %m", uniform->name);
		return;
	}
	GLfloat *fvalues = uniform->value;
	GLint *ivalues = uniform->value;
	for (int i = 0; i < nbentries; i++)
	{
		json_t *entry = json_array_get(jvalue, i);
		if (type == Uniform_FLOAT_e)
			fvalues[i] = json_real_value(entry);
		if (type == Uniform_INT_e)
			ivalues[i] = json_integer_value(entry);
	}
}

static int _glprog_uniform_size(GLProgram_Uniform_t *uniform)
{
	int ret = -1;
	switch (uniform->type & ~Uniform_SHARED_e)
	{
	case Uniform_INT_e:
		ret = sizeof(GLint);
	break;
	case Uniform_FLOAT_e:
		ret = sizeof(GLfloat);
	break;
	case Uniform_FVEC2_e:
		ret = sizeof(GLfloat) * 2;
	break;
	case Uniform_FVEC3_e:
		ret = sizeof(GLfloat) * 3;
	break;
	case Uniform_FVEC4_e:
		ret = sizeof(GLfloat) * 4;
	break;
	case Uniform_IVEC2_e:
		ret = sizeof(GLint) * 2;
	break;
	case Uniform_IVEC3_e:
		ret = sizeof(GLint) * 3;
	break;
	case Uniform_IVEC4_e:
		ret = sizeof(GLint) * 4;
	break;
	case Uniform_MAT2_e:
		ret = sizeof(GLfloat) * 2 * 2;
	break;
	case Uniform_MAT3_e:
		ret = sizeof(GLfloat) * 3 * 3;
	break;
	case Uniform_MAT4_e:
		ret = sizeof(GLfloat) * 4 * 4;
	break;
	default:
		ret = -1;
	break;
	}
	return ret;
}

static int _glprog_uniform_setvalue(GLProgram_Uniform_t *uniform, GLProgram_t *program, json_t *jvalue)
{
	int ret = -1;
	if (jvalue && json_is_string(jvalue))
	{
		const char *value = json_string_value(jvalue);
		switch (uniform->type & ~(Uniform_SHARED_e | Uniform_FUNC_e))
		{
		case Uniform_SAMPLER_e:
		{
			if (!uniform->value)
			{
				for (GLProgram_t *it = program->list; it != NULL; it = it->next)
				{
					if (it->config->name && !strcasecmp(value, it->config->name))
					{
						uniform->value = it->out;
						if (it->out)
						{
							it->out->unit = program->lasttextureid++;
							it->out->loc = glGetUniformLocation(program->ID, uniform->name);
						}
					}
				}
			}
			if (!uniform->value)
				uniform->value = gltexture_loadTGA(program, uniform->name, value);
			if (uniform->value)
				ret = 0;
		}
		break;
		}
	}
	if (!uniform->value)
	{
		int size = _glprog_uniform_size(uniform);
		if (size > 0)
		{
			uniform->value = malloc(size);
			if (!uniform->value)
				err("segl: %s memory allocation error %m", uniform->name);
		}
	}
	if (!uniform->value)
		return ret;
	if (jvalue && json_is_number(jvalue))
	{
		switch (uniform->type & ~Uniform_SHARED_e)
		{
		case Uniform_INT_e:
			*(GLint *)uniform->value = json_integer_value(jvalue);
			ret = 0;
		break;
		case Uniform_FLOAT_e:
			*(GLfloat *)uniform->value = json_real_value(jvalue);
			ret = 0;
		break;
		default:
			err("segl: settings mal formatted");
		}
	}
	if (jvalue && json_is_array(jvalue))
	{
		switch (uniform->type & ~Uniform_SHARED_e)
		{
		case Uniform_FVEC2_e:
			_glprog_uniform_setarray(uniform, jvalue, 2, Uniform_FLOAT_e);
			ret = 0;
		break;
		case Uniform_FVEC3_e:
			_glprog_uniform_setarray(uniform, jvalue, 3, Uniform_FLOAT_e);
			ret = 0;
		break;
		case Uniform_FVEC4_e:
			_glprog_uniform_setarray(uniform, jvalue, 4, Uniform_FLOAT_e);
			ret = 0;
		break;
		case Uniform_IVEC2_e:
			_glprog_uniform_setarray(uniform, jvalue, 2, Uniform_INT_e);
			ret = 0;
		break;
		case Uniform_IVEC3_e:
			_glprog_uniform_setarray(uniform, jvalue, 3, Uniform_INT_e);
			ret = 0;
		break;
		case Uniform_IVEC4_e:
			_glprog_uniform_setarray(uniform, jvalue, 4, Uniform_INT_e);
			ret = 0;
		break;
		case Uniform_MAT2_e:
			_glprog_uniform_setarray(uniform, jvalue, 2 * 2, Uniform_FLOAT_e);
			ret = 0;
		break;
		case Uniform_MAT3_e:
			_glprog_uniform_setarray(uniform, jvalue, 3 * 3, Uniform_FLOAT_e);
			ret = 0;
		break;
		case Uniform_MAT4_e:
			_glprog_uniform_setarray(uniform, jvalue, 4 * 4, Uniform_FLOAT_e);
			ret = 0;
		break;
		default:
		break;
		}
	}
	return ret;
}

static GLProgram_Uniform_t * _glprog_uniform_create(void *setting)
{
	json_t *jsetting = setting;
	GLProgram_Uniform_t *uniform = calloc(1, sizeof(*uniform));
	json_t *jname = json_object_get(jsetting, "name");
	if (jname && json_is_string(jname))
	{
		uniform->name = json_string_value(jname);
	}
	json_t *jtype = json_object_get(jsetting, "type");
	uniform->type = Uniform_UNKNOWN_e;
	if (jtype && json_is_string(jtype))
	{
		const char *value = json_string_value(jtype);
		if (!strcmp(value, "int"))
			uniform->type = Uniform_INT_e;
		else if (!strcmp(value, "float"))
			uniform->type = Uniform_FLOAT_e;
		else if (!strcmp(value, "vec2"))
			uniform->type = Uniform_FVEC2_e;
		else if (!strcmp(value, "vec3"))
			uniform->type = Uniform_FVEC3_e;
		else if (!strcmp(value, "vec4"))
			uniform->type = Uniform_FVEC4_e;
		else if (!strcmp(value, "ivec2"))
			uniform->type = Uniform_IVEC2_e;
		else if (!strcmp(value, "ivec3"))
			uniform->type = Uniform_IVEC3_e;
		else if (!strcmp(value, "ivec4"))
			uniform->type = Uniform_IVEC4_e;
		else if (!strcmp(value, "mat2"))
			uniform->type = Uniform_MAT2_e;
		else if (!strcmp(value, "mat3"))
			uniform->type = Uniform_MAT3_e;
		else if (!strcmp(value, "mat4"))
			uniform->type = Uniform_MAT4_e;
		else if (!strcmp(value, "sampler"))
		{
			/// function are not modifiable with setting
			json_t *jvalue = json_object_get(jsetting, "value");
			if (jvalue && json_is_string(jvalue))
			{
				uniform->type = Uniform_SAMPLER_e;
			}
		}
		else if (!strcmp(value, "func"))
		{
			/// function are not modifiable with setting
			json_t *jvalue = json_object_get(jsetting, "value");
			if (jvalue && json_is_string(jvalue))
			{
				const char *value = NULL;
				value = json_string_value(jvalue);
				GLProgram_Function_t *func = glprog_function_get(value);
				if (func)
				{
					uniform->value = func->entry_point;
					uniform->type = func->out_type;
					uniform->type |= Uniform_FUNC_e;
				}
				else
					uniform->type = Uniform_UNKNOWN_e;
			}
		}
		uniform->config = setting;
	}
	if (uniform->type == Uniform_UNKNOWN_e)
	{
		free(uniform);
		uniform = NULL;
	}
	return uniform;
}

static int _glprog_setcontrols(GLProgram_t *program, json_t *jsettings)
{
	if (jsettings && json_is_array(jsettings))
	{
		json_t *jsetting = NULL;
		int i = 0;
		json_array_foreach(jsettings, i, jsetting)
		{
			json_t *jname = json_object_get(jsetting, "name");
			if (!jname || ! json_is_string(jname))
			{
				continue;
			}
			for (GLProgram_Uniform_t *uniform = program->controls; uniform; uniform = uniform->next)
			{
				if (!strcasecmp(json_string_value(jname), uniform->name))
				{
					json_t *jvalue = json_object_get(jsetting, "value");
					_glprog_uniform_setvalue(uniform, program, jvalue);
				}
			}
		}
	}
	else if (jsettings && json_is_object(jsettings))
	{
		json_t *jname = json_object_get(jsettings, "name");
		if (jname && json_is_string(jname))
		{
			for (GLProgram_Uniform_t *uniform = program->controls; uniform; uniform = uniform->next)
			{
				if (!strcasecmp(json_string_value(jname), uniform->name))
				{
					json_t *jvalue = json_object_get(jsettings, "value");
					_glprog_uniform_setvalue(uniform, program, jvalue);
				}
			}
		}
	}
	return 0;
}

static int _glprog_loadjsonsetting(GLProgram_t *programs, json_t *jprogram)
{
	int ret = -1;
	for (GLProgram_t *program = programs; program; program = program->next)
	{
		json_t *jname = json_object_get(jprogram, "name");
		const EGLConfig_Program_t *config = program->config;
		if (config && config->name && jname && json_is_string(jname) &&
			strcasecmp(json_string_value(jname), config->name) != 0)
		{
			continue;
		}
		json_t *jcontrols = json_object_get(jprogram, "controls");
		ret = _glprog_setcontrols(program, jcontrols);
	}
	return ret;
}

static int glprog_loadjsonsetting(GLProgram_t *programs, void *entry)
{
	int ret = -1;
	json_t *jsetting = entry;
	if (jsetting && json_is_array(jsetting))
	{
		int index;
		json_t *jprogram;
		json_array_foreach(jsetting, index, jprogram)
		{
			_glprog_loadjsonsetting(programs, jprogram);
		}
	}
	if (jsetting && json_is_object(jsetting))
	{
		_glprog_loadjsonsetting(programs, jsetting);
	}
	return ret;
}

static int _glprog_loadjsontexture(EGLConfig_Program_t *config, json_t *texture)
{
	json_t *source = NULL;
	if (texture && json_is_object(texture))
	{
		texture = json_object_get(texture, "name");
		source = json_object_get(texture, "src");
	}
	if (source && json_is_string(source))
	{
		const char *value = json_string_value(source);
		config->input.src = value;
	}
	if (texture && json_is_string(texture))
	{
		const char *value = json_string_value(texture);
		config->input.name = value;
		if (!source)
			config->input.src = value;
	}
	return 0;
}

static int _glprog_loadjsonconfiguration(EGLConfig_Program_t *config, json_t *jconfig)
{
	json_t *disable = json_object_get(jconfig, "disable");
	if (disable && json_is_boolean(disable) && json_is_true(disable))
	{
		return -1;
	}
	json_t *name = json_object_get(jconfig, "name");
	if (name && json_is_string(name))
	{
		const char *value = json_string_value(name);
		config->name = value;
	}
	json_t *texture = json_object_get(jconfig, "texture");
	if (texture)
		_glprog_loadjsontexture(config, texture);
	json_t *vertex = json_object_get(jconfig, "vertex");
	if (vertex && json_is_string(vertex))
	{
		const char *value = json_string_value(vertex);
		config->vertex = value;
	}
	json_t *fragment = json_object_get(jconfig, "fragment");
	if (fragment && json_is_string(fragment))
	{
		const char *value = json_string_value(fragment);
		config->fragments[0] = value;
	}
	if (fragment && json_is_array(fragment))
	{
		int index = 0;
		json_t *string;
		json_array_foreach(fragment, index, string)
		{
			if (json_is_string(string))
			{
				const char *value = json_string_value(string);
				config->fragments[index] = value;
			}
		}
	}
	json_t *controls = json_object_get(jconfig, "controls");
	if (controls && json_is_array(controls))
	{
		json_t *control = NULL;
		int i = 0;
		json_array_foreach(controls, i, control)
		{
			GLProgram_Uniform_t *uniform = _glprog_uniform_create(control);
			if (uniform)
			{
				uniform->next = config->controls;
				config->controls = uniform;
			}
		}
	}
	else if (controls && json_is_object(controls))
	{
		GLProgram_Uniform_t *uniform = _glprog_uniform_create(controls);
		if (uniform)
		{
			uniform->next = config->controls;
			config->controls = uniform;
		}
	}
	return 0;
}

int glprog_loadjsonconfiguration(void *arg, void *entry)
{
	// This will inverse the list of programs before usage
	EGLConfig_Program_t *first = NULL;
	EGLConfig_Program_t *previous = NULL;
	json_t *jconfig = entry;
	if (jconfig && json_is_array(jconfig))
	{
		json_t *jfield = NULL;
		int i = 0;
		json_array_foreach(jconfig, i, jfield)
		{
			EGLConfig_Program_t *config = calloc(1, sizeof(*config));
			if (_glprog_loadjsonconfiguration(config, jfield))
			{
				free(config);
				continue;
			}
			config->entry = jfield;
			if (first == NULL)
				first = config;
			if (previous)
				previous->next = config;
			previous = config;
		}
	}
	else if (jconfig && json_is_object(jconfig))
	{
		EGLConfig_Program_t *config = calloc(1, sizeof(*first));
		if(_glprog_loadjsonconfiguration(config, jconfig))
		{
			free(config);
		}
		else
		{
			config->entry = jconfig;
			first = config;
			config->name = _gles2_ops.name;
		}
	}
	if (arg != NULL)
	{
		EGLConfig_Program_t **prgconfig = arg;
		*prgconfig = first;
	}
	return 0;
}

static GLProgram_Function_t _time_func =
{
	.name = "time",
	.entry_point = _time,
	.out_type = Uniform_FLOAT_e,
};
static GLProgram_Function_t _frame_func =
{
	.name = "frame",
	.entry_point = _frame,
	.out_type = Uniform_FLOAT_e,
};
#endif

static void _glprog_uniform_destroy(GLProgram_Uniform_t *uniform)
{
	if (!(uniform->type & Uniform_SHARED_e) &&
		!(uniform->type & Uniform_FUNC_e))
	{
		free(uniform->value);
	}
	free(uniform);
}

static EGLProg_ops_t _gles2_ops = {
	.name = "gles2",
	.create = glprog_create,
	.create_controler = glprog_create_controler,
	.setup = glprog_setup,
	.setoutput = glprog_setoutput,
	.buffer = {
		.create = gltexture_create,
		.attach = gltexture_attach,
		.id = gltexture_id,
		.framebuffer = gltexture_framebuffer,
		.destroy = gltexture_destroy,
	},
	.run = glprog_run,
	.stop = glprog_stop,
	.flush = glprog_flush,
	.setuniform = glprog_setuniform,
	.destroy = glprog_destroy,
	.loadjsonsetting = glprog_loadjsonsetting,
	.loadjsonconfiguration = glprog_loadjsonconfiguration,
};

#include <dlfcn.h>

#ifdef HAVE_JANSSON
static void __attribute__ ((constructor)) glprog_init()
{
	glprog_function_append_t _glprog_function_append;
	void *hdl = dlopen(NULL, RTLD_NOW);
	_glprog_function_append = dlsym(hdl, "glprog_function_append");
	if (_glprog_function_append)
	{
		_glprog_function_append(&_time_func);
		_glprog_function_append(&_frame_func);
	}
}
#endif

static void __attribute__ ((constructor)) segl_init()
{
	_egl_initprototypes();

	segl_program_ops_append_t _segl_program_ops_append;
	void *hdl = dlopen(NULL, RTLD_NOW);
	_segl_program_ops_append = dlsym(hdl, "segl_program_ops_append");
	if (_segl_program_ops_append)
	{
		_segl_program_ops_append(&_gles2_ops);
	}
}
