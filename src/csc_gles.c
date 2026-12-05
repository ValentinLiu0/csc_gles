#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#include <drm/drm_fourcc.h>

#include <csc_gles.h>
#include <csc_gles_log.h>

#include "csc_gles_gles_support.h"
#include "csc_gles_shaders.h"

static PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR = nullptr;
static PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR = nullptr;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES = nullptr;

static PFNGLCREATEMEMORYOBJECTSEXTPROC glCreateMemoryObjectsEXT = nullptr;
static PFNGLDELETEMEMORYOBJECTSEXTPROC glDeleteMemoryObjectsEXT = nullptr;
static PFNGLIMPORTMEMORYFDEXTPROC glImportMemoryFdEXT = nullptr;
static PFNGLBUFFERSTORAGEMEMEXTPROC glBufferStorageMemEXT = nullptr;

static EGLDisplay g_egl_display;
static EGLContext g_egl_context;

static bool g_allow_khr_ext = false;
static bool g_allow_memory_object = false;

/*
 * The EGL/GLES context is process-global. Several codec2 components (and the
 * encoder/decoder) may share this library, so keep a reference count and
 * serialize GL work instead of tearing the context down underneath a user.
 */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_refcount;

/* Programs are expensive to compile/link; keep them for the context lifetime. */
static GLuint g_program_nv12_to_rgba;
static GLuint g_program_nv15_to_rgba;
static GLuint g_program_rgba_to_nv12;
static GLuint g_program_rgba_to_nv12_strided;
static GLuint g_program_rgba1010102_to_nv15;

bool csc_gles_is_ready(void)
{
	if (!g_egl_display || !g_egl_context) {
		return false;
	}

	if (g_allow_khr_ext &&
		(!eglCreateImageKHR || !eglDestroyImageKHR || !glEGLImageTargetTexture2DOES)
	)
		return false;

	return true;
}

static bool gl_has_extension(const char *ext)
{
	GLint count = 0;
	glGetIntegerv(GL_NUM_EXTENSIONS, &count);
	for (GLint i = 0; i < count; i++) {
		const char *name = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i);
		if (name && strcmp(name, ext) == 0)
			return true;
	}
	return false;
}

static bool csc_gles_init_locked(void)
{
	// Create and initialize EGL display
	EGLint major, minor;
	g_egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(g_egl_display, &major, &minor)) {
		LOG_E("eglInitialize failed: 0x%04x\n", eglGetError());
		return false;
	}
	if (!eglBindAPI(EGL_OPENGL_ES_API)) {
		LOG_E("eglBindAPI failed: 0x%x\n", eglGetError());
		return false;
	}
	LOG_I("EGL version: %d.%d\n", major, minor);
	
	// Check KHR extensions
	// FIXME: Surfaceless context is not necessary.
	if (!gles_is_ext_supported(g_egl_display, "EGL_KHR_image_base") ||
		!gles_is_ext_supported(g_egl_display, "EGL_KHR_gl_texture_2D_image") ||
		!gles_is_ext_supported(g_egl_display, "EGL_KHR_surfaceless_context")
	) {
		LOG_W("Some required KHR extensions are not supported!");
		return false;
	} else {
		g_allow_khr_ext = true;
	}

	// Create and bind EGL context
	const EGLint config_attrs[] = {
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8,
		EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 8,
		EGL_NONE
	};
	EGLConfig egl_config;
	EGLint num_configs;
	if (!eglChooseConfig(g_egl_display, config_attrs, &egl_config, 1, &num_configs) || num_configs == 0) {
		LOG_E("eglChooseConfig failed: 0x%x\n", eglGetError());
		return false;
	}
	LOG_D("Get %d EGL configs.\n", num_configs);
	EGLint context_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	g_egl_context = eglCreateContext(g_egl_display, egl_config, EGL_NO_CONTEXT, context_attrs);
		
	if (!eglMakeCurrent(
		g_egl_display,
		EGL_NO_SURFACE,
		EGL_NO_SURFACE,
		g_egl_context
	)) {
		LOG_E("eglMakeCurrent failed: 0x%x\n", eglGetError());
		return false;
	}
	LOG_I("GLES renderer: %s\n", glGetString(GL_RENDERER));

	// Fetch EGL functions
	if (g_allow_khr_ext) {
		eglCreateImageKHR = (PFNEGLCREATEIMAGEKHRPROC) eglGetProcAddress("eglCreateImageKHR");
		eglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC) eglGetProcAddress("eglDestroyImageKHR");
		glEGLImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC) eglGetProcAddress("glEGLImageTargetTexture2DOES");

		if (!eglCreateImageKHR || !eglDestroyImageKHR || !glEGLImageTargetTexture2DOES) {
			LOG_E("Required KHR extension functions is unreachable, set g_allow_khr_ext to false.\n");
			g_allow_khr_ext = false;
		}
		LOG_D("Founded functions:\n\teglCreateImageKHR: %p\n\teglDestroyImageKHR: %p \n\tglEGLImageTargetTexture2DOES: %p\n",
			eglCreateImageKHR, eglDestroyImageKHR, glEGLImageTargetTexture2DOES);
	}

	/*
	 * GL_EXT_memory_object_fd lets the compute shader write straight into a
	 * DMA-BUF, which removes the CPU copy when encoding RGBA input.
	 */
	g_allow_memory_object = gl_has_extension("GL_EXT_memory_object") &&
				gl_has_extension("GL_EXT_memory_object_fd");
	if (g_allow_memory_object) {
		glCreateMemoryObjectsEXT = (PFNGLCREATEMEMORYOBJECTSEXTPROC)
			eglGetProcAddress("glCreateMemoryObjectsEXT");
		glDeleteMemoryObjectsEXT = (PFNGLDELETEMEMORYOBJECTSEXTPROC)
			eglGetProcAddress("glDeleteMemoryObjectsEXT");
		glImportMemoryFdEXT = (PFNGLIMPORTMEMORYFDEXTPROC)
			eglGetProcAddress("glImportMemoryFdEXT");
		glBufferStorageMemEXT = (PFNGLBUFFERSTORAGEMEMEXTPROC)
			eglGetProcAddress("glBufferStorageMemEXT");
		if (!glCreateMemoryObjectsEXT || !glDeleteMemoryObjectsEXT ||
		    !glImportMemoryFdEXT || !glBufferStorageMemEXT) {
			LOG_W("GL_EXT_memory_object_fd functions are unreachable\n");
			g_allow_memory_object = false;
		}
	}
	LOG_I("GL_EXT_memory_object_fd %s\n", g_allow_memory_object ? "available" : "unavailable");

	/* Never leave the shared context current on the initializing thread. */
	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	return true;
}

static bool csc_gles_make_current_locked(void)
{
	if (!g_egl_display || !g_egl_context)
		return false;

	if (!eglMakeCurrent(
		g_egl_display,
		EGL_NO_SURFACE,
		EGL_NO_SURFACE,
		g_egl_context
	)) {
		LOG_E("eglMakeCurrent failed: 0x%x\n", eglGetError());
		return false;
	}

	return true;
}

static bool get_graphics_program(
	GLuint *cache, const char *vertex_src, const char *fragment_src)
{
	if (*cache)
		return true;

	GLuint program = 0;
	if (!gles_create_graphics_program(vertex_src, fragment_src, &program))
		return false;

	*cache = program;
	return true;
}

static bool get_compute_program(GLuint *cache, const char *shader_src)
{
	if (*cache)
		return true;

	GLuint program = 0;
	if (!gles_create_compute_program(shader_src, &program))
		return false;

	*cache = program;
	return true;
}

bool csc_gles_init(void)
{
	pthread_mutex_lock(&g_lock);

	if (g_refcount > 0) {
		bool ok = csc_gles_make_current_locked();
		if (ok) {
			g_refcount++;
			eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		}
		pthread_mutex_unlock(&g_lock);
		return ok;
	}

	if (!csc_gles_init_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	g_refcount = 1;
	pthread_mutex_unlock(&g_lock);
	return true;
}

void csc_gles_deinit(void)
{
	pthread_mutex_lock(&g_lock);

	if (g_refcount == 0) {
		pthread_mutex_unlock(&g_lock);
		return;
	}

	if (--g_refcount > 0) {
		pthread_mutex_unlock(&g_lock);
		return;
	}

	eglCreateImageKHR = nullptr;
	eglDestroyImageKHR = nullptr;
	glEGLImageTargetTexture2DOES = nullptr;
	glCreateMemoryObjectsEXT = nullptr;
	glDeleteMemoryObjectsEXT = nullptr;
	glImportMemoryFdEXT = nullptr;
	glBufferStorageMemEXT = nullptr;
	g_allow_memory_object = false;

	if (g_egl_display && g_egl_context)
		eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, g_egl_context);

	if (g_program_nv12_to_rgba)
		glDeleteProgram(g_program_nv12_to_rgba);
	if (g_program_nv15_to_rgba)
		glDeleteProgram(g_program_nv15_to_rgba);
	if (g_program_rgba_to_nv12)
		glDeleteProgram(g_program_rgba_to_nv12);
	if (g_program_rgba_to_nv12_strided)
		glDeleteProgram(g_program_rgba_to_nv12_strided);
	if (g_program_rgba1010102_to_nv15)
		glDeleteProgram(g_program_rgba1010102_to_nv15);
	g_program_nv12_to_rgba = 0;
	g_program_nv15_to_rgba = 0;
	g_program_rgba_to_nv12 = 0;
	g_program_rgba_to_nv12_strided = 0;
	g_program_rgba1010102_to_nv15 = 0;

	if (g_egl_display) {
		eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		if (g_egl_context)
			eglDestroyContext(g_egl_display, g_egl_context);
		eglTerminate(g_egl_display);
	}

	g_egl_context = EGL_NO_CONTEXT;
	g_egl_display = EGL_NO_DISPLAY;
	g_allow_khr_ext = false;
	gles_reset_extensions();

	pthread_mutex_unlock(&g_lock);
}

bool csc_gles_check_ext(const char *ext_str)
{
	return gles_is_ext_supported(g_egl_display, ext_str);
}

static void setup_texture_2d(GLuint tex, GLenum min_filter)
{
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min_filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, min_filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

/*
 * Wrap a single DMA-BUF plane as a GL_TEXTURE_2D through an EGLImage.
 * width/height are in pixels, offset/pitch in bytes.
 */
static bool make_egl_texture(int width, int height, int fourcc,
			     int fd, int offset, int pitch, GLuint *out_tex)
{
	if (!eglCreateImageKHR || !glEGLImageTargetTexture2DOES ||
	    width <= 0 || height <= 0 || fd < 0 || pitch <= 0)
		return false;

	EGLImageKHR image = eglCreateImageKHR(
		g_egl_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
		(EGLClientBuffer)NULL,
		(EGLint[]){
			EGL_WIDTH, width,
			EGL_HEIGHT, height,
			EGL_LINUX_DRM_FOURCC_EXT, fourcc,
			EGL_DMA_BUF_PLANE0_FD_EXT, fd,
			EGL_DMA_BUF_PLANE0_OFFSET_EXT, offset,
			EGL_DMA_BUF_PLANE0_PITCH_EXT, pitch,
			EGL_NONE
		});
	if (image == EGL_NO_IMAGE_KHR) {
		LOG_D("eglCreateImageKHR failed for fourcc 0x%x: 0x%x\n",
		      fourcc, eglGetError());
		return false;
	}

	while (glGetError() != GL_NO_ERROR)
		;

	GLuint tex = 0;
	glGenTextures(1, &tex);
	setup_texture_2d(tex, GL_LINEAR);
	glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
	eglDestroyImageKHR(g_egl_display, image);
	glBindTexture(GL_TEXTURE_2D, 0);

	if (glGetError() != GL_NO_ERROR) {
		glDeleteTextures(1, &tex);
		return false;
	}
	*out_tex = tex;
	return true;
}

static bool import_nv12_dmabuf_locked(int width, int height, int fd,
				      int y_offset, int y_stride,
				      int uv_offset, int uv_stride,
				      csc_gles_imported_buffer_t **out_buf)
{
	if (!out_buf || width <= 0 || height <= 0 || (width & 1) || (height & 1) ||
	    fd < 0 || y_stride < width || uv_stride < width)
		return false;

	nv12_buffer_t *nv = (nv12_buffer_t *)calloc(1, sizeof(*nv));
	if (!nv)
		return false;
	nv->y_width = width;
	nv->y_height = height;
	nv->uv_width = width / 2;
	nv->uv_height = height / 2;

	if (!make_egl_texture(width, height, DRM_FORMAT_R8,
			      fd, y_offset, y_stride, &nv->y_tex_id)) {
		LOG_D("Cannot import NV12 Y plane as R8, falling back\n");
		free(nv);
		return false;
	}
	if (!make_egl_texture(width / 2, height / 2, DRM_FORMAT_GR88,
			      fd, uv_offset, uv_stride, &nv->uv_tex_id)) {
		LOG_D("Cannot import NV12 UV plane as GR88, falling back\n");
		glDeleteTextures(1, &nv->y_tex_id);
		free(nv);
		return false;
	}

	csc_gles_imported_buffer_t *buf =
		(csc_gles_imported_buffer_t *)calloc(1, sizeof(*buf));
	if (!buf) {
		glDeleteTextures(1, &nv->y_tex_id);
		glDeleteTextures(1, &nv->uv_tex_id);
		free(nv);
		return false;
	}
	buf->type = CSC_GLES_BUFFER_TYPE_NV12;
	buf->buffer.nv12_buffer = nv;
	*out_buf = buf;
	return true;
}

bool csc_gles_import_nv12_dmabuf(const int width, const int height,
				 const int fd,
				 const int y_offset, const int y_stride,
				 const int uv_offset, const int uv_stride,
				 csc_gles_imported_buffer_t **out_buf)
{
	if (!out_buf)
		return false;
	*out_buf = nullptr;

	pthread_mutex_lock(&g_lock);
	if (!csc_gles_is_ready() || !csc_gles_make_current_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	bool ok = import_nv12_dmabuf_locked(width, height, fd,
					    y_offset, y_stride,
					    uv_offset, uv_stride, out_buf);

	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	pthread_mutex_unlock(&g_lock);
	return ok;
}

bool csc_gles_import_dmabuf_with_stride(const csc_gles_buffer_type_t type,
					const int width, const int height,
					const int stride, const int fd,
					csc_gles_imported_buffer_t **out_buf)
{
	if (!out_buf)
		return false;
	*out_buf = nullptr;

	if (width <= 0 || height <= 0 || stride <= 0 || fd < 0)
		return false;

	pthread_mutex_lock(&g_lock);
	if (!csc_gles_is_ready() || !csc_gles_make_current_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	bool ok = false;
	switch (type) {
	case CSC_GLES_BUFFER_TYPE_RGBA8888:
	case CSC_GLES_BUFFER_TYPE_RGBA1010102: {
		GLuint tex = 0;
		int fourcc = (type == CSC_GLES_BUFFER_TYPE_RGBA8888)
				     ? DRM_FORMAT_ABGR8888
				     : DRM_FORMAT_ABGR2101010;
		if (make_egl_texture(width, height, fourcc, fd, 0, stride, &tex)) {
			csc_gles_imported_buffer_t *buf =
				(csc_gles_imported_buffer_t *)calloc(1, sizeof(*buf));
			rgba_buffer_t *rgba = (rgba_buffer_t *)calloc(1, sizeof(*rgba));
			if (buf && rgba) {
				rgba->tex_id = tex;
				rgba->width = width;
				rgba->height = height;
				buf->type = type;
				buf->buffer.rgba_buffer = rgba;
				*out_buf = buf;
				ok = true;
			} else {
				free(buf);
				free(rgba);
			}
			if (!ok)
				glDeleteTextures(1, &tex);
		}
	} break;
	case CSC_GLES_BUFFER_TYPE_NV12:
		/* Tightly packed NV12: the UV plane follows the luma plane. */
		ok = import_nv12_dmabuf_locked(width, height, fd,
					       0, stride,
					       stride * height, stride, out_buf);
		break;
	default:
		LOG_E("Unsupported buffer type: %u\n", type);
		break;
	}

	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	pthread_mutex_unlock(&g_lock);
	return ok;
}

bool csc_gles_import_dmabuf(const csc_gles_buffer_type_t type,
			    const int width, const int height,
			    const int fd,
			    csc_gles_imported_buffer_t **out_buf)
{
	int stride = width * 4;
	if (type == CSC_GLES_BUFFER_TYPE_NV12)
		stride = width;
	return csc_gles_import_dmabuf_with_stride(type, width, height, stride, fd, out_buf);
}

bool csc_gles_import_mem(const csc_gles_buffer_type_t type,
			 const int width, const int height,
			 const void *src,
			 csc_gles_imported_buffer_t **out_buf)
{
	if (!out_buf || !src || width <= 0 || height <= 0)
		return false;
	*out_buf = nullptr;

	if (type != CSC_GLES_BUFFER_TYPE_RGBA8888 &&
	    type != CSC_GLES_BUFFER_TYPE_RGBA1010102) {
		LOG_E("Unsupported in-memory buffer type: %u\n", type);
		return false;
	}

	pthread_mutex_lock(&g_lock);
	if (!csc_gles_is_ready() || !csc_gles_make_current_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	rgba_buffer_t *rgba = (rgba_buffer_t *)calloc(1, sizeof(*rgba));
	csc_gles_imported_buffer_t *buf =
		(csc_gles_imported_buffer_t *)calloc(1, sizeof(*buf));
	if (!rgba || !buf) {
		free(rgba);
		free(buf);
		eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	rgba->width = width;
	rgba->height = height;
	glGenTextures(1, &rgba->tex_id);
	setup_texture_2d(rgba->tex_id, GL_LINEAR);
	if (type == CSC_GLES_BUFFER_TYPE_RGBA8888) {
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
			     GL_RGBA, GL_UNSIGNED_BYTE, src);
	} else {
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB10_A2, width, height, 0,
			     GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, src);
	}
	glBindTexture(GL_TEXTURE_2D, 0);

	buf->type = type;
	buf->buffer.rgba_buffer = rgba;
	*out_buf = buf;

	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	pthread_mutex_unlock(&g_lock);
	return true;
}

void csc_gles_free_buffer(csc_gles_imported_buffer_t *buf)
{
	if (!buf)
		return;

	pthread_mutex_lock(&g_lock);
	if (csc_gles_is_ready() && csc_gles_make_current_locked()) {
		switch (buf->type) {
		case CSC_GLES_BUFFER_TYPE_RGBA8888:
		case CSC_GLES_BUFFER_TYPE_RGBA1010102:
			if (buf->buffer.rgba_buffer) {
				glDeleteTextures(1, &buf->buffer.rgba_buffer->tex_id);
				free(buf->buffer.rgba_buffer);
			}
			break;
		case CSC_GLES_BUFFER_TYPE_NV12:
			if (buf->buffer.nv12_buffer) {
				glDeleteTextures(1, &buf->buffer.nv12_buffer->y_tex_id);
				glDeleteTextures(1, &buf->buffer.nv12_buffer->uv_tex_id);
				free(buf->buffer.nv12_buffer);
			}
			break;
		default:
			LOG_E("Unsupported buffer type: %u, nothing to do.\n", buf->type);
			break;
		}
		eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	}
	free(buf);
	pthread_mutex_unlock(&g_lock);
}


static bool csc_gles_convert_rgba8888_to_nv12_locked(const csc_gles_imported_buffer_t *buf, GLuint *out_ssbo, size_t *out_sz)
{
	if (!out_ssbo || !out_sz) {
		LOG_W("Invalid output pointer! You may not able to fetch the result.");
	}

	if (buf->type != CSC_GLES_BUFFER_TYPE_RGBA8888) {
		LOG_E("The imported buffer type is not RGBA8888!\n");
		return false;
	}

	int width = buf->buffer.rgba_buffer->width;
	int height = buf->buffer.rgba_buffer->height;
	GLuint rgba_tex_id = buf->buffer.rgba_buffer->tex_id;

	if (width <= 0 || height <= 0 || (width & 3) || (height & 1)) {
		LOG_E("NV12 requires width%%4==0 and height%%2==0!\n");
		return false;
	}

	if (!get_compute_program(&g_program_rgba_to_nv12,
				 rgba8888tonv12_compute_shader_src)) {
		return false;
	}
	GLuint program = g_program_rgba_to_nv12;

	size_t nv12_total_size = (size_t)width * (size_t)height * 3 / 2;
	// Create the SSBO output of shader
	GLuint ssbo;
	glGenBuffers(1, &ssbo);
	glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
	glBufferData(GL_SHADER_STORAGE_BUFFER,
		     nv12_total_size, NULL, GL_STREAM_READ);
	glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
	glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
	LOG_I("Created SSBO %u\n", ssbo);

	// Set program params
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, rgba_tex_id);
	glUseProgram(program);
	glUniform1i(glGetUniformLocation(program, "tex_src"), 0);
	glUniform1i(glGetUniformLocation(program, "in_width"), width);
	glUniform1i(glGetUniformLocation(program, "in_height"), height);

	// Compute
	/*
	 * local_size = 8x8，
	 * Each invocation handle 4x2 pixels,
	 * Each workgroup coverred 32x16 pixels.
	 */
	glDispatchCompute((width + 31) / 32,
			  (height + 15) / 16,
			  1);

	LOG_D("Converting finished and %zu bytes data were generated\n", nv12_total_size);

	if (out_sz)
		*out_sz = nv12_total_size;
	if (out_ssbo)
		*out_ssbo = ssbo;

	return true;
}

bool csc_gles_convert_rgba8888_to_nv12(const csc_gles_imported_buffer_t *buf, GLuint *out_ssbo, size_t *out_sz)
{
	pthread_mutex_lock(&g_lock);

	if (!csc_gles_is_ready() || !csc_gles_make_current_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	bool ok = csc_gles_convert_rgba8888_to_nv12_locked(buf, out_ssbo, out_sz);

	pthread_mutex_unlock(&g_lock);
	return ok;
}

static void get_kr_kb(csc_gles_color_space_t color_space, float *kr, float *kb)
{
	switch (color_space) {
	case CSC_GLES_COLOR_SPACE_BT709:
		*kr = 0.2126f;
		*kb = 0.0722f;
		break;
	case CSC_GLES_COLOR_SPACE_BT2020:
		*kr = 0.2627f;
		*kb = 0.0593f;
		break;
	case CSC_GLES_COLOR_SPACE_BT601:
	default:
		*kr = 0.2990f;
		*kb = 0.1140f;
		break;
	}
}

/* Defined below; used by the RGBA -> NV12 compute path. */
static void build_rgb_to_yuv_matrix(csc_gles_color_space_t color_space,
				    GLfloat matrix[9]);

static void get_yuv_range_params(bool full_range,
				 float *y_offset, float *y_scale,
				 float *c_offset, float *c_scale)
{
	if (full_range) {
		*y_offset = 0.0f;
		*y_scale = 255.0f;
		*c_offset = 128.0f;
		*c_scale = 255.0f;
	} else {
		*y_offset = 16.0f;
		*y_scale = 219.0f;
		*c_offset = 128.0f;
		*c_scale = 224.0f;
	}
}

static void build_yuv_to_rgb_matrix_common(
	float kr, float kb,
	float y_scale, float c_scale,
	float y_offset, float c_offset,
	GLfloat matrix[9], GLfloat offset[3])
{
	const float kg = 1.0f - kr - kb;
	const float rv = 2.0f * (1.0f - kr) * c_scale;
	const float bu = 2.0f * (1.0f - kb) * c_scale;
	const float gu = -2.0f * kb * (1.0f - kb) / kg * c_scale;
	const float gv = -2.0f * kr * (1.0f - kr) / kg * c_scale;

	/* Rows are R, G, B; columns are Y, U, V. */
	matrix[0] = y_scale; matrix[1] = 0.0f; matrix[2] = rv;
	matrix[3] = y_scale; matrix[4] = gu;   matrix[5] = gv;
	matrix[6] = y_scale; matrix[7] = bu;   matrix[8] = 0.0f;

	offset[0] = -(matrix[0] * y_offset + matrix[2] * c_offset);
	offset[1] = -(matrix[3] * y_offset + matrix[4] * c_offset + matrix[5] * c_offset);
	offset[2] = -(matrix[6] * y_offset + matrix[7] * c_offset);
}

static void build_yuv_to_rgb_matrix(
	csc_gles_color_space_t color_space, bool full_range,
	GLfloat matrix[9], GLfloat offset[3])
{
	float kr;
	float kb;
	get_kr_kb(color_space, &kr, &kb);
	build_yuv_to_rgb_matrix_common(
		kr, kb,
		full_range ? 1.0f : 255.0f / 219.0f,
		full_range ? 1.0f : 255.0f / 224.0f,
		full_range ? 0.0f : 16.0f / 255.0f,
		128.0f / 255.0f,
		matrix, offset);
}

static void build_yuv_to_rgb_matrix_10bit(
	csc_gles_color_space_t color_space, bool full_range,
	GLfloat matrix[9], GLfloat offset[3])
{
	float kr;
	float kb;
	get_kr_kb(color_space, &kr, &kb);
	build_yuv_to_rgb_matrix_common(
		kr, kb,
		full_range ? 1.0f : 1023.0f / 876.0f,
		full_range ? 1.0f : 1023.0f / 896.0f,
		full_range ? 0.0f : 64.0f / 1023.0f,
		512.0f / 1023.0f,
		matrix, offset);
}

static bool csc_gles_convert_nv12_to_rgba_locked(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride, bool dst_10bit,
	csc_gles_color_space_t color_space, bool full_range)
{
	GLuint y_tex = 0;
	GLuint uv_tex = 0;
	GLuint dst_tex = 0;
	GLuint fbo = 0;
	GLuint vbo = 0;
	GLuint program = 0;
	GLint pos_loc = -1;
	EGLImageKHR image = EGL_NO_IMAGE_KHR;
	bool ok = false;

	if (width <= 0 || height <= 0 ||
	    (width & 1) || (height & 1) ||
	    !y_data || !uv_data ||
	    y_stride < width || uv_stride < width ||
	    (uv_stride & 1) || dst_fd < 0 ||
	    dst_stride < width * 4) {
		LOG_E("Invalid NV12->RGBA parameters\n");
		return false;
	}

	if (!eglCreateImageKHR || !glEGLImageTargetTexture2DOES) {
		LOG_E("EGL image functions are unavailable\n");
		return false;
	}

	GLfloat matrix[9];
	GLfloat offset[3];
	build_yuv_to_rgb_matrix(color_space, full_range, matrix, offset);

	while (glGetError() != GL_NO_ERROR)
		;

	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

	glGenTextures(1, &y_tex);
	glBindTexture(GL_TEXTURE_2D, y_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, y_stride);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, width, height, 0,
		     GL_RED, GL_UNSIGNED_BYTE, y_data);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

	glGenTextures(1, &uv_tex);
	glBindTexture(GL_TEXTURE_2D, uv_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, uv_stride / 2);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, width / 2, height / 2, 0,
		     GL_RG, GL_UNSIGNED_BYTE, uv_data);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

	image = eglCreateImageKHR(
		g_egl_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
		(EGLClientBuffer)NULL,
		(EGLint[]){
			EGL_WIDTH, width,
			EGL_HEIGHT, height,
			EGL_LINUX_DRM_FOURCC_EXT,
			dst_10bit ? DRM_FORMAT_ABGR2101010 : DRM_FORMAT_ABGR8888,
			EGL_DMA_BUF_PLANE0_FD_EXT, dst_fd,
			EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
			EGL_DMA_BUF_PLANE0_PITCH_EXT, dst_stride,
			EGL_NONE
		});
	if (image == EGL_NO_IMAGE_KHR) {
		LOG_E("Failed to create destination EGL image, err 0x%x\n", eglGetError());
		goto cleanup;
	}

	glGenTextures(1, &dst_tex);
	glBindTexture(GL_TEXTURE_2D, dst_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
	eglDestroyImageKHR(g_egl_display, image);
	image = EGL_NO_IMAGE_KHR;

	if (!get_graphics_program(
		&g_program_nv12_to_rgba,
		nv12torgba8888_vertex_shader_src,
		nv12torgba8888_fragment_shader_src)) {
		goto cleanup;
	}
	program = g_program_nv12_to_rgba;

	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, dst_tex, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		LOG_E("Destination framebuffer is incomplete\n");
		goto cleanup;
	}

	static const GLfloat vertices[] = {
		-1.0f, -1.0f,
		 1.0f, -1.0f,
		-1.0f,  1.0f,
		 1.0f,  1.0f,
	};
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);

	pos_loc = glGetAttribLocation(program, "a_pos");
	if (pos_loc < 0) {
		LOG_E("Failed to find a_pos attribute\n");
		goto cleanup;
	}

	glUseProgram(program);
	glUniform1i(glGetUniformLocation(program, "u_y"), 0);
	glUniform1i(glGetUniformLocation(program, "u_uv"), 1);
	glUniformMatrix3fv(glGetUniformLocation(program, "u_matrix"),
			   1, GL_TRUE, matrix);
	glUniform3fv(glGetUniformLocation(program, "u_offset"), 1, offset);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, y_tex);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, uv_tex);

	glViewport(0, 0, width, height);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glEnableVertexAttribArray((GLuint)pos_loc);
	glVertexAttribPointer((GLuint)pos_loc, 2, GL_FLOAT, GL_FALSE, 0, 0);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glFinish();

	ok = (glGetError() == GL_NO_ERROR);

cleanup:
	if (image != EGL_NO_IMAGE_KHR)
		eglDestroyImageKHR(g_egl_display, image);
	if (fbo)
		glDeleteFramebuffers(1, &fbo);
	if (vbo)
		glDeleteBuffers(1, &vbo);
	if (y_tex)
		glDeleteTextures(1, &y_tex);
	if (uv_tex)
		glDeleteTextures(1, &uv_tex);
	if (dst_tex)
		glDeleteTextures(1, &dst_tex);

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glUseProgram(0);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	if (pos_loc >= 0)
		glDisableVertexAttribArray((GLuint)pos_loc);
	glActiveTexture(GL_TEXTURE0);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

	return ok;
}

bool csc_gles_convert_nv12_to_rgba8888(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride,
	csc_gles_color_space_t color_space, bool full_range)
{
	pthread_mutex_lock(&g_lock);

	if (!csc_gles_is_ready() || !csc_gles_make_current_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	bool ok = csc_gles_convert_nv12_to_rgba_locked(
		width, height, y_data, y_stride, uv_data, uv_stride,
		dst_fd, dst_stride, false, color_space, full_range);

	/* Do not leave the shared context current on this thread. */
	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

	pthread_mutex_unlock(&g_lock);
	return ok;
}

bool csc_gles_convert_nv12_to_rgba1010102(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride,
	csc_gles_color_space_t color_space, bool full_range)
{
	pthread_mutex_lock(&g_lock);

	if (!csc_gles_is_ready() || !csc_gles_make_current_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	bool ok = csc_gles_convert_nv12_to_rgba_locked(
		width, height, y_data, y_stride, uv_data, uv_stride,
		dst_fd, dst_stride, true, color_space, full_range);

	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	pthread_mutex_unlock(&g_lock);
	return ok;
}

static bool csc_gles_draw_to_dmabuf_locked(
	int width, int height, int dst_fd, int dst_stride, bool dst_10bit,
	GLuint program, GLuint y_tex, GLuint uv_tex,
	const GLfloat matrix[9], const GLfloat offset[3])
{
	GLuint dst_tex = 0;
	GLuint fbo = 0;
	GLuint vbo = 0;
	GLint pos_loc = -1;
	EGLImageKHR image = EGL_NO_IMAGE_KHR;
	bool ok = false;

	if (!eglCreateImageKHR || !glEGLImageTargetTexture2DOES) {
		LOG_E("EGL image functions are unavailable\n");
		return false;
	}

	image = eglCreateImageKHR(
		g_egl_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
		(EGLClientBuffer)NULL,
		(EGLint[]){
			EGL_WIDTH, width,
			EGL_HEIGHT, height,
			EGL_LINUX_DRM_FOURCC_EXT,
			dst_10bit ? DRM_FORMAT_ABGR2101010 : DRM_FORMAT_ABGR8888,
			EGL_DMA_BUF_PLANE0_FD_EXT, dst_fd,
			EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
			EGL_DMA_BUF_PLANE0_PITCH_EXT, dst_stride,
			EGL_NONE
		});
	if (image == EGL_NO_IMAGE_KHR) {
		LOG_E("Failed to create destination EGL image, err 0x%x\n", eglGetError());
		goto cleanup;
	}

	glGenTextures(1, &dst_tex);
	glBindTexture(GL_TEXTURE_2D, dst_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
	eglDestroyImageKHR(g_egl_display, image);
	image = EGL_NO_IMAGE_KHR;

	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, dst_tex, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		LOG_E("Destination framebuffer is incomplete\n");
		goto cleanup;
	}

	static const GLfloat vertices[] = {
		-1.0f, -1.0f,
		 1.0f, -1.0f,
		-1.0f,  1.0f,
		 1.0f,  1.0f,
	};
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);

	pos_loc = glGetAttribLocation(program, "a_pos");
	if (pos_loc < 0) {
		LOG_E("Failed to find a_pos attribute\n");
		goto cleanup;
	}

	glUseProgram(program);
	glUniform1i(glGetUniformLocation(program, "u_y"), 0);
	glUniform1i(glGetUniformLocation(program, "u_uv"), 1);
	glUniformMatrix3fv(glGetUniformLocation(program, "u_matrix"),
			   1, GL_TRUE, matrix);
	glUniform3fv(glGetUniformLocation(program, "u_offset"), 1, offset);

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, y_tex);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, uv_tex);

	glViewport(0, 0, width, height);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glEnableVertexAttribArray((GLuint)pos_loc);
	glVertexAttribPointer((GLuint)pos_loc, 2, GL_FLOAT, GL_FALSE, 0, 0);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glFinish();

	ok = (glGetError() == GL_NO_ERROR);

cleanup:
	if (image != EGL_NO_IMAGE_KHR)
		eglDestroyImageKHR(g_egl_display, image);
	if (fbo)
		glDeleteFramebuffers(1, &fbo);
	if (vbo)
		glDeleteBuffers(1, &vbo);
	if (dst_tex)
		glDeleteTextures(1, &dst_tex);

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glUseProgram(0);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	if (pos_loc >= 0)
		glDisableVertexAttribArray((GLuint)pos_loc);
	glActiveTexture(GL_TEXTURE0);

	return ok;
}

static bool csc_gles_convert_nv12_imported_locked(
	const csc_gles_imported_buffer_t *buf, int dst_fd, int dst_stride,
	bool dst_10bit, csc_gles_color_space_t color_space, bool full_range)
{
	if (!buf || buf->type != CSC_GLES_BUFFER_TYPE_NV12 ||
	    !buf->buffer.nv12_buffer || dst_fd < 0) {
		return false;
	}

	const nv12_buffer_t *nv = buf->buffer.nv12_buffer;
	if (!get_graphics_program(&g_program_nv12_to_rgba,
				  nv12torgba8888_vertex_shader_src,
				  nv12torgba8888_fragment_shader_src)) {
		return false;
	}

	GLfloat matrix[9];
	GLfloat offset[3];
	build_yuv_to_rgb_matrix(color_space, full_range, matrix, offset);

	return csc_gles_draw_to_dmabuf_locked(
		nv->y_width, nv->y_height, dst_fd, dst_stride, dst_10bit,
		g_program_nv12_to_rgba, nv->y_tex_id, nv->uv_tex_id,
		matrix, offset);
}

bool csc_gles_convert_nv12_imported_to_rgba8888(
	const csc_gles_imported_buffer_t *buf,
	const int dst_fd, const int dst_stride,
	const csc_gles_color_space_t color_space, const bool full_range)
{
	pthread_mutex_lock(&g_lock);

	if (!csc_gles_is_ready() || !csc_gles_make_current_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	bool ok = csc_gles_convert_nv12_imported_locked(
		buf, dst_fd, dst_stride, false, color_space, full_range);

	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	pthread_mutex_unlock(&g_lock);
	return ok;
}

bool csc_gles_convert_nv12_imported_to_rgba1010102(
	const csc_gles_imported_buffer_t *buf,
	const int dst_fd, const int dst_stride,
	const csc_gles_color_space_t color_space, const bool full_range)
{
	pthread_mutex_lock(&g_lock);

	if (!csc_gles_is_ready() || !csc_gles_make_current_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	bool ok = csc_gles_convert_nv12_imported_locked(
		buf, dst_fd, dst_stride, true, color_space, full_range);

	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	pthread_mutex_unlock(&g_lock);
	return ok;
}

static bool upload_rgba_to_nv12_ssbo_locked(
	const rgba_buffer_t *rgba, GLuint ssbo,
	int y_stride, int uv_offset, int uv_stride,
	csc_gles_color_space_t color_space, bool full_range)
{
	if (!rgba || y_stride < rgba->width || uv_stride < rgba->width ||
	    (y_stride & 3) || (uv_stride & 3) || (uv_offset & 3)) {
		return false;
	}

	if (!get_compute_program(&g_program_rgba_to_nv12_strided,
				 rgba8888tonv12_strided_compute_shader_src)) {
		return false;
	}

	int width = rgba->width;
	int height = rgba->height;
	GLfloat matrix[9];
	float y_off, y_scale, c_off, c_scale;
	build_rgb_to_yuv_matrix(color_space, matrix);
	get_yuv_range_params(full_range, &y_off, &y_scale, &c_off, &c_scale);

	glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
	glUseProgram(g_program_rgba_to_nv12_strided);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, rgba->tex_id);
	glUniform1i(glGetUniformLocation(g_program_rgba_to_nv12_strided, "tex_src"), 0);
	glUniform1i(glGetUniformLocation(g_program_rgba_to_nv12_strided, "in_width"), width);
	glUniform1i(glGetUniformLocation(g_program_rgba_to_nv12_strided, "in_height"), height);
	glUniform1i(glGetUniformLocation(g_program_rgba_to_nv12_strided, "y_stride"), y_stride);
	glUniform1i(glGetUniformLocation(g_program_rgba_to_nv12_strided, "uv_offset"), uv_offset);
	glUniform1i(glGetUniformLocation(g_program_rgba_to_nv12_strided, "uv_stride"), uv_stride);
	glUniformMatrix3fv(glGetUniformLocation(g_program_rgba_to_nv12_strided, "u_rgb_to_yuv"),
			   1, GL_TRUE, matrix);
	glUniform1f(glGetUniformLocation(g_program_rgba_to_nv12_strided, "u_y_offset"), y_off);
	glUniform1f(glGetUniformLocation(g_program_rgba_to_nv12_strided, "u_y_scale"), y_scale);
	glUniform1f(glGetUniformLocation(g_program_rgba_to_nv12_strided, "u_c_offset"), c_off);
	glUniform1f(glGetUniformLocation(g_program_rgba_to_nv12_strided, "u_c_scale"), c_scale);

	glDispatchCompute((width + 31) / 32, (height + 15) / 16, 1);
	glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);

	return glGetError() == GL_NO_ERROR;
}

static bool copy_nv12_strided(const void *src, size_t src_size,
			      int dst_fd, size_t dst_size,
			      int width, int height,
			      int y_stride, int uv_offset, int uv_stride)
{
	if (!src || src_size < (size_t)width * height * 3 / 2 ||
	    dst_fd < 0 || y_stride < width || uv_stride < width ||
	    (size_t)uv_offset + (size_t)uv_stride * (height / 2) > dst_size) {
		return false;
	}

	void *dst = mmap(nullptr, dst_size, PROT_READ | PROT_WRITE,
			 MAP_SHARED, dst_fd, 0);
	if (dst == MAP_FAILED)
		return false;

	const uint8_t *src_y = (const uint8_t *)src;
	const uint8_t *src_uv = src_y + (size_t)width * height;
	uint8_t *dst_y = (uint8_t *)dst;
	uint8_t *dst_uv = dst_y + uv_offset;

	for (int y = 0; y < height; y++)
		memcpy(dst_y + (size_t)y * y_stride, src_y + (size_t)y * width, width);
	for (int y = 0; y < height / 2; y++)
		memcpy(dst_uv + (size_t)y * uv_stride, src_uv + (size_t)y * width, width);

	munmap(dst, dst_size);
	return true;
}

bool csc_gles_convert_rgba8888_to_nv12_dmabuf(
	const csc_gles_imported_buffer_t *buf,
	const int dst_fd, const size_t dst_size,
	const int y_stride, const int uv_offset, const int uv_stride,
	const csc_gles_color_space_t color_space, const bool full_range)
{
	if (!buf ||
	    (buf->type != CSC_GLES_BUFFER_TYPE_RGBA8888 &&
	     buf->type != CSC_GLES_BUFFER_TYPE_RGBA1010102) ||
	    !buf->buffer.rgba_buffer || dst_fd < 0 || dst_size == 0) {
		return false;
	}

	const rgba_buffer_t *rgba = buf->buffer.rgba_buffer;
	int width = rgba->width;
	int height = rgba->height;
	if (width <= 0 || height <= 0 || (width & 1) || (height & 1) ||
	    y_stride < width || uv_stride < width ||
	    (size_t)uv_offset < (size_t)y_stride * height ||
	    (size_t)uv_offset + (size_t)uv_stride * (height / 2) > dst_size) {
		return false;
	}

	pthread_mutex_lock(&g_lock);
	if (!csc_gles_is_ready() || !csc_gles_make_current_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	bool ok = false;

	/*
	 * Preferred path: bind the destination DMA-BUF as the compute shader
	 * storage buffer so the GPU writes the NV12 planes in place.
	 */
	if (g_allow_memory_object &&
	    !(y_stride & 3) && !(uv_stride & 3) && !(uv_offset & 3)) {
		GLuint mem = 0;
		GLuint ssbo = 0;
		int fd = dup(dst_fd);
		if (fd >= 0) {
			while (glGetError() != GL_NO_ERROR)
				;
			glCreateMemoryObjectsEXT(1, &mem);
			glImportMemoryFdEXT(mem, (GLuint64)dst_size,
					    GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd);
			if (glGetError() != GL_NO_ERROR)
				close(fd);
			else {
				glGenBuffers(1, &ssbo);
				glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
				glBufferStorageMemEXT(GL_SHADER_STORAGE_BUFFER,
						      (GLsizeiptr)dst_size, mem, 0);
				if (glGetError() == GL_NO_ERROR) {
					ok = upload_rgba_to_nv12_ssbo_locked(
						rgba, ssbo, y_stride, uv_offset,
						uv_stride, color_space, full_range);
				}
				if (ok)
					glFinish();
			}
			if (ssbo)
				glDeleteBuffers(1, &ssbo);
			if (mem)
				glDeleteMemoryObjectsEXT(1, &mem);
		}
	}

	if (!ok) {
		/*
		 * Fallback: convert into a tightly packed SSBO and copy it into
		 * the destination with the right plane strides.
		 */
		while (glGetError() != GL_NO_ERROR)
			;
		GLuint ssbo = 0;
		size_t tight_size = (size_t)width * height * 3 / 2;
		glGenBuffers(1, &ssbo);
		glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
		glBufferData(GL_SHADER_STORAGE_BUFFER, tight_size, nullptr, GL_STREAM_READ);
		if (glGetError() == GL_NO_ERROR &&
		    upload_rgba_to_nv12_ssbo_locked(rgba, ssbo, width,
						    width * height, width,
						    color_space, full_range)) {
			void *mapped = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0,
							tight_size, GL_MAP_READ_BIT);
			if (mapped) {
				ok = copy_nv12_strided(mapped, tight_size, dst_fd,
						       dst_size, width, height,
						       y_stride, uv_offset, uv_stride);
				glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
			}
		}
		if (ssbo)
			glDeleteBuffers(1, &ssbo);
	}

	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	pthread_mutex_unlock(&g_lock);
	return ok;
}

static bool csc_gles_convert_nv15_to_rgba_locked(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride, bool dst_10bit,
	csc_gles_color_space_t color_space, bool full_range)
{
	GLuint y_tex = 0;
	GLuint uv_tex = 0;
	GLuint program = 0;
	GLfloat matrix[9];
	GLfloat offset[3];
	int packed_width;
	bool ok = false;

	if (width <= 0 || height <= 0 ||
	    (width & 3) || (height & 1) ||
	    !y_data || !uv_data || dst_fd < 0 ||
	    dst_stride < width * 4) {
		LOG_E("Invalid NV15->RGBA parameters\n");
		return false;
	}

	packed_width = (width / 4) * 5;
	if (y_stride < packed_width || uv_stride < packed_width) {
		LOG_E("Invalid NV15 strides (%d/%d < %d)\n",
		      y_stride, uv_stride, packed_width);
		return false;
	}

	build_yuv_to_rgb_matrix_10bit(color_space, full_range, matrix, offset);

	while (glGetError() != GL_NO_ERROR)
		;

	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

	glGenTextures(1, &y_tex);
	glBindTexture(GL_TEXTURE_2D, y_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, y_stride);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_R8UI, y_stride, height, 0,
		     GL_RED_INTEGER, GL_UNSIGNED_BYTE, y_data);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

	glGenTextures(1, &uv_tex);
	glBindTexture(GL_TEXTURE_2D, uv_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, uv_stride);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_R8UI, uv_stride, height / 2, 0,
		     GL_RED_INTEGER, GL_UNSIGNED_BYTE, uv_data);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

	if (!get_graphics_program(
		&g_program_nv15_to_rgba,
		nv12torgba8888_vertex_shader_src,
		nv15torgba_fragment_shader_src)) {
		goto cleanup;
	}
	program = g_program_nv15_to_rgba;

	ok = csc_gles_draw_to_dmabuf_locked(
		width, height, dst_fd, dst_stride, dst_10bit,
		program, y_tex, uv_tex, matrix, offset);

cleanup:
	if (y_tex)
		glDeleteTextures(1, &y_tex);
	if (uv_tex)
		glDeleteTextures(1, &uv_tex);
	glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

	return ok;
}

static bool csc_gles_convert_nv15_to_rgba(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride, bool dst_10bit,
	csc_gles_color_space_t color_space, bool full_range)
{
	pthread_mutex_lock(&g_lock);

	if (!csc_gles_is_ready() || !csc_gles_make_current_locked()) {
		pthread_mutex_unlock(&g_lock);
		return false;
	}

	bool ok = csc_gles_convert_nv15_to_rgba_locked(
		width, height, y_data, y_stride, uv_data, uv_stride,
		dst_fd, dst_stride, dst_10bit, color_space, full_range);

	eglMakeCurrent(g_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

	pthread_mutex_unlock(&g_lock);
	return ok;
}

bool csc_gles_convert_nv15_to_rgba8888(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride,
	csc_gles_color_space_t color_space, bool full_range)
{
	return csc_gles_convert_nv15_to_rgba(
		width, height, y_data, y_stride, uv_data, uv_stride,
		dst_fd, dst_stride, false, color_space, full_range);
}

bool csc_gles_convert_nv15_to_rgba1010102(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride,
	csc_gles_color_space_t color_space, bool full_range)
{
	return csc_gles_convert_nv15_to_rgba(
		width, height, y_data, y_stride, uv_data, uv_stride,
		dst_fd, dst_stride, true, color_space, full_range);
}

static void build_rgb_to_yuv_matrix(
	csc_gles_color_space_t color_space, GLfloat matrix[9])
{
	float kr;
	float kb;
	get_kr_kb(color_space, &kr, &kb);
	const float kg = 1.0f - kr - kb;

	matrix[0] = kr;
	matrix[1] = kg;
	matrix[2] = kb;
	matrix[3] = -kr / (2.0f * (1.0f - kb));
	matrix[4] = -kg / (2.0f * (1.0f - kb));
	matrix[5] = 0.5f;
	matrix[6] = 0.5f;
	matrix[7] = -kg / (2.0f * (1.0f - kr));
	matrix[8] = -kb / (2.0f * (1.0f - kr));
}

bool csc_gles_convert_rgba1010102_to_nv15(
	const csc_gles_imported_buffer_t *buf,
	GLuint *out_ssbo, size_t *out_sz,
	csc_gles_color_space_t color_space, bool full_range)
{
	if (!buf || buf->type != CSC_GLES_BUFFER_TYPE_RGBA1010102 ||
	    !out_ssbo || !out_sz) {
		LOG_E("Invalid RGBA1010102->NV15 parameters\n");
		return false;
	}

	int width = buf->buffer.rgba_buffer->width;
	int height = buf->buffer.rgba_buffer->height;
	if (width <= 0 || height <= 0 || (width & 3) || (height & 1)) {
		LOG_E("NV15 requires width%%4==0 and height%%2==0\n");
		return false;
	}

	int packed_width = (width / 4) * 5;
	size_t total = (size_t)packed_width * height * 3 / 2;
	size_t alloc = (total + 3) & ~(size_t)3;
	GLuint word_count = (GLuint)(alloc / 4);
	GLuint ssbo = 0;
	GLuint program = 0;
	GLfloat matrix[9];
	bool ok = false;

	pthread_mutex_lock(&g_lock);

	if (!csc_gles_is_ready() || !csc_gles_make_current_locked())
		goto unlock;

	build_rgb_to_yuv_matrix(color_space, matrix);
	while (glGetError() != GL_NO_ERROR)
		;

	glGenBuffers(1, &ssbo);
	glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
	glBufferData(GL_SHADER_STORAGE_BUFFER, alloc, NULL, GL_STREAM_READ);
	glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);

	if (!get_compute_program(
		&g_program_rgba1010102_to_nv15,
		rgba1010102tonv15_compute_shader_src)) {
		goto unlock;
	}
	program = g_program_rgba1010102_to_nv15;

	glUseProgram(program);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, buf->buffer.rgba_buffer->tex_id);
	glUniform1i(glGetUniformLocation(program, "tex_src"), 0);
	glUniform1i(glGetUniformLocation(program, "in_width"), width);
	glUniform1i(glGetUniformLocation(program, "in_height"), height);
	glUniform1i(glGetUniformLocation(program, "packed_width"), packed_width);
	glUniformMatrix3fv(glGetUniformLocation(program, "u_rgb_to_yuv"),
			   1, GL_TRUE, matrix);
	glUniform1f(glGetUniformLocation(program, "u_y_offset"),
		    full_range ? 0.0f : 64.0f);
	glUniform1f(glGetUniformLocation(program, "u_y_scale"),
		    full_range ? 1023.0f : 876.0f);
	glUniform1f(glGetUniformLocation(program, "u_c_offset"), 512.0f);
	glUniform1f(glGetUniformLocation(program, "u_c_scale"),
		    full_range ? 1023.0f : 896.0f);

	glDispatchCompute((word_count + 63) / 64, 1, 1);

	glUseProgram(0);

	*out_ssbo = ssbo;
	*out_sz = total;
	ssbo = 0;
	ok = true;

unlock:
	if (ssbo)
		glDeleteBuffers(1, &ssbo);

	pthread_mutex_unlock(&g_lock);
	return ok;
}

bool csc_gles_ssbo_map(const GLuint ssbo, size_t sz, void **out_data)
{
	if (!out_data) {
		LOG_E("Invalid output pointer %p!", out_data);
		return false;
	}

	glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT |
		GL_BUFFER_UPDATE_BARRIER_BIT);

	glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
	void *mapped = glMapBufferRange(
		GL_SHADER_STORAGE_BUFFER, 0,
		(GLsizeiptr)sz, GL_MAP_READ_BIT);
	if (!mapped) {
		LOG_E("Failed to map SSBO to CPU side memory\n");
		return false;
	}

	*out_data = mapped;
	return true;
}

bool csc_gles_ssbo_unmap(const GLuint ssbo)
{
	glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
	
	return (glGetError() == GL_NO_ERROR) ? true : false;
}
