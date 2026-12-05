#ifndef CSC_GLES_H
#define CSC_GLES_H

#include <stdlib.h>

/**
 * Most prebuilt OpenGL ES libraries are not presented the extended functions
 * We should load it dynamically toi use them.
 */
#undef EGL_EGLEXT_PROTOTYPES
#undef GL_GLEXT_PROTOTYPES

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3.h>
#include <GLES3/gl31.h>

#ifdef __cplusplus
extern "C" {
#endif

/// FIXME: Shall we need this?
///**
// * Uniform error code.
// * No error: 0;
// * Linux error: errno + 0;
// * GL error: glGetError() + 20000;
// * EGL error eglGetError() + 40000;
// *
// * GL_NO_ERROR = 0; EGL_SUCCESS = 0x3000;
// */
//typedef unsigned int csc_gles_err;

//static inline csc_gles_err _wrap_gl_err(const GLuint gl_err)
//{
//	return (gl_err + 20000);
//}

//static inline csc_gles_err _wrap_egl_err(const EGLint egl_err)
//{
//	return (egl_err + 40000);
//}

//static inline bool _is_error(const csc_gles_err err) {
//	if (err != 0 && err != _wrap_egl_err(EGL_SUCCESS))
//		return true;

//	return false;
//}

typedef enum csc_gles_buffer_type {
	CSC_GLES_BUFFER_TYPE_RGBA8888,
	CSC_GLES_BUFFER_TYPE_NV12,
	CSC_GLES_BUFFER_TYPE_RGBA1010102,
	CSC_GLES_BUFFER_TYPE_MAX
} csc_gles_buffer_type_t, buffer_type_t;

typedef enum csc_gles_color_space {
	CSC_GLES_COLOR_SPACE_BT601 = 0,
	CSC_GLES_COLOR_SPACE_BT709,
	CSC_GLES_COLOR_SPACE_BT2020,
} csc_gles_color_space_t;

typedef struct csc_gles_imported_rgba_buffer {
	GLuint tex_id;
	int width;
	int height;
} csc_gles_imported_rgba_buffer_t, rgba_buffer_t;

typedef struct csc_gles_imported_nv12_buffer {
	GLuint y_tex_id;
	int y_width;
	int y_height;
	GLuint uv_tex_id;
	int uv_width;
	int uv_height;
} csc_gles_imported_nv12_buffer_t, nv12_buffer_t;

typedef struct csc_gles_imported_buffer {
	buffer_type_t type;
	union {
		rgba_buffer_t *rgba_buffer;
		nv12_buffer_t *nv12_buffer;
	} buffer;
} csc_gles_imported_buffer_t;

/**
 * Fetch the working status of csc_gles library.
 * Returns whether the library function can be called.
 * If returned false, call csc_gles_init() function.
 */
bool csc_gles_is_ready(void);
/**
 * Initialize the csc_gles library. This should be called at first.
 * Return the initialization status of library.
 * Return true if initialized successfully.
 */
bool csc_gles_init(void);
/**
 * De-initialize the csc_gles library. Call this if this library is
 * no longer needed to be used. And call csc_gles_init() after next
 * using.
 */
void csc_gles_deinit(void);

bool csc_gles_check_ext(const char *ext_str);

bool csc_gles_import_mem(const csc_gles_buffer_type_t type,
			 const int width, const int height,
			 const void *src,
			 csc_gles_imported_buffer_t **out_buf);
bool csc_gles_import_dmabuf(const csc_gles_buffer_type_t type,
			    const int width, const int height,
			    const int fd,
			    csc_gles_imported_buffer_t **out_buf);

/**
 * Import a DMA-BUF with an explicit row stride in bytes. The plain
 * csc_gles_import_dmabuf() assumes a tightly packed buffer, which is not
 * true for gralloc buffers with padding.
 */
bool csc_gles_import_dmabuf_with_stride(const csc_gles_buffer_type_t type,
					const int width, const int height,
					const int stride, const int fd,
					csc_gles_imported_buffer_t **out_buf);

/**
 * Import a single-plane NV12 DMA-BUF as two GLES textures (Y as R8, UV as
 * RG8) so it can be sampled directly by the NV12 -> RGBA shader. Offsets and
 * strides are in bytes. Returns false when the EGL implementation cannot
 * import the planes; callers should then fall back to the CPU upload path in
 * csc_gles_convert_nv12_to_rgba8888().
 */
bool csc_gles_import_nv12_dmabuf(const int width, const int height,
				 const int fd,
				 const int y_offset, const int y_stride,
				 const int uv_offset, const int uv_stride,
				 csc_gles_imported_buffer_t **out_buf);

/**
 * Convert a buffer previously imported with csc_gles_import_nv12_dmabuf()
 * into an RGBA8888 DMA-BUF. Both source and destination stay on the GPU.
 */
bool csc_gles_convert_nv12_imported_to_rgba8888(
	const csc_gles_imported_buffer_t *buf,
	const int dst_fd, const int dst_stride,
	const csc_gles_color_space_t color_space, const bool full_range);

/**
 * Convert an imported RGBA8888 buffer directly into an NV12 DMA-BUF with
 * explicit plane strides. When the driver supports GL_EXT_memory_object_fd
 * the compute shader writes into the DMA-BUF without a CPU copy; otherwise a
 * stride-aware CPU copy is used as a fallback.
 *
 * y_stride, uv_offset and uv_stride are in bytes. dst_size is the total size
 * of the destination DMA-BUF.
 */
bool csc_gles_convert_rgba8888_to_nv12_dmabuf(
	const csc_gles_imported_buffer_t *buf,
	const int dst_fd, const size_t dst_size,
	const int y_stride, const int uv_offset, const int uv_stride,
	const csc_gles_color_space_t color_space, const bool full_range);
void csc_gles_free_buffer(csc_gles_imported_buffer_t *buf);

bool csc_gles_convert_rgba8888_to_nv12(const csc_gles_imported_buffer_t *buf, GLuint *out_ssbo, size_t *out_sz);

/**
 * Convert RGBA1010102 to packed 10-bit YUV420SP (NV15 / MPP_FMT_YUV420SP_10BIT).
 * The result is written to an SSBO that the caller maps with
 * csc_gles_ssbo_map() and copies to the destination planes. The packed
 * output is tightly laid out: Y rows of (width / 4 * 5) bytes followed by
 * height / 2 UV rows of the same byte width. width must be a multiple of 4
 * and height must be even.
 */
bool csc_gles_convert_rgba1010102_to_nv15(
	const csc_gles_imported_buffer_t *buf,
	GLuint *out_ssbo, size_t *out_sz,
	csc_gles_color_space_t color_space, bool full_range);

/**
 * Convert an NV12 frame (Y and UV planes) to RGBA8888 and render it directly
 * into a DMA-BUF. The destination buffer must be a linear RGBA8888 buffer
 * with a pitch of dst_stride bytes. This is the reverse of
 * csc_gles_convert_rgba8888_to_nv12() and uses a GLES fragment shader, so
 * the destination is written by the GPU without a CPU copy.
 *
 * y_stride / uv_stride are byte strides; uv_data points at interleaved U/V.
 * width and height must be even (NV12 source).
 */
bool csc_gles_convert_nv12_to_rgba8888(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride,
	csc_gles_color_space_t color_space, bool full_range);

/**
 * Convert an NV12 frame (CPU pointers) to RGBA1010102 and render it directly
 * into a DMA-BUF.
 */
bool csc_gles_convert_nv12_to_rgba1010102(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride,
	csc_gles_color_space_t color_space, bool full_range);

/**
 * Convert an imported NV12 buffer to RGBA1010102 directly into a DMA-BUF.
 */
bool csc_gles_convert_nv12_imported_to_rgba1010102(
	const csc_gles_imported_buffer_t *buf,
	const int dst_fd, const int dst_stride,
	const csc_gles_color_space_t color_space, const bool full_range);

/**
 * Convert packed 10-bit YUV420SP (NV15 / MPP_FMT_YUV420SP_10BIT) to
 * RGBA8888 or RGBA1010102, rendering directly into a DMA-BUF.
 *
 * Every four 10-bit samples of a plane are packed into five bytes, little
 * endian, exactly like MPP's private 10-bit format. height must be even;
 * widths that are not a multiple of four are unpacked from the padded final
 * group. y_stride / uv_stride are byte strides; the UV plane has
 * height / 2 rows.
 */
bool csc_gles_convert_nv15_to_rgba8888(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride,
	csc_gles_color_space_t color_space, bool full_range);

bool csc_gles_convert_nv15_to_rgba1010102(
	int width, int height,
	const void *y_data, int y_stride,
	const void *uv_data, int uv_stride,
	int dst_fd, int dst_stride,
	csc_gles_color_space_t color_space, bool full_range);

bool csc_gles_ssbo_map(const GLuint ssbo, size_t sz, void **out_data);
bool csc_gles_ssbo_unmap(const GLuint ssbo);

#ifdef __cplusplus
}
#endif

#endif // CSC_GLES_H