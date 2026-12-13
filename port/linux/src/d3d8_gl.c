/*
D3D8_GL.C

The Xbox Direct3D 8 device, implemented with OpenGL 4.5.

The game drives the device through the XDK's inline functions, which keep
the "simple" render states in D3D__RenderState and call into this file for
everything else. At each draw the full state is read back from there and
translated: the vertex program into GLSL once per shader (nv2a_vsh.c), the
pixel shader - texture stages and register combiners, 57 render states -
into GLSL once per combination (nv2a_psh.c), and the rest into GL state.

Conventions carried over from the Xbox:
- Clip space is D3D's (depth 0..1, y down in window space). glClipControl
  (GL_UPPER_LEFT, GL_ZERO_TO_ONE) makes GL agree, so viewports, scissors and
  texture rows line up with D3D's top-left origin; the window blit at
  Present flips the image back for display.
- Render targets and textures are identified by the physical address in
  their Data field. A texture whose data is a render target samples the GL
  render target directly (render-to-texture).
- Vertex data is read from guest memory at draw time.
*/

#include "xgpu.h"
#include "halo_port_window.h"
#include "sdl_platform.h"
#include "halo_ui_pointer.h"
#include "port_config.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef HALO_ANDROID
#include <pthread.h>
#include <unistd.h>
#ifdef HALO_ANDROID
#include "posix.h"
#endif
#include "halo_android_controls.h"
#endif

void d3d8_surface_initialize(D3DSurface *surface, D3DFORMAT format, unsigned long width, unsigned long height);
void d3d8_surface_resize(D3DSurface *surface, D3DFORMAT format, unsigned long width, unsigned long height);

#ifdef HALO_ANDROID
/* OpenGL ES 3 (port/android/README.md): the desktop formats, enumerants
and entry points used below that ES lacks */
#define GL_BGRA GL_RGBA
#define glDepthRange glDepthRangef
#define glClearDepth glClearDepthf
#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84fe
#endif
#ifndef GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84ff
#endif
#ifndef GL_TEXTURE_BORDER_COLOR
#define GL_TEXTURE_BORDER_COLOR 0x1004
#endif
#ifndef GL_CLAMP_TO_BORDER
#define GL_CLAMP_TO_BORDER 0x812d
#endif

/* what the context supports (gl_initialize) */
struct xgpu_capabilities xgpu_capabilities;
/* Keep the pointer path for ES 3.0 and NVIDIA (android_use_vertex_bindings). */
static BOOL vertex_bindings_supported;
/* NVIDIA: skeletal (animated) models run their original NV2A programs on
the CPU (the NVIDIA CPU skeletal vertices section below) */
static BOOL android_cpu_skeletal_vertices;
static GLuint android_cpu_vertex_shader;
static BOOL android_cpu_vertex_shader_attempted;
static struct nv2a_cpu_program *android_active_cpu_program;

/* NVIDIA reads lens flare visibility without waiting for the GPU (the
latest finished hardware result); every other GPU keeps its wait */
static BOOL android_visibility_wait(void)
{
	return !android_cpu_skeletal_vertices;
}

static BOOL android_is_nvidia(const char *vendor, const char *renderer)
{
	return (vendor && strstr(vendor, "NVIDIA")) ||
		(renderer && strstr(renderer, "NVIDIA"));
}

static BOOL android_use_vertex_bindings(GLint major, GLint minor, const char *vendor, const char *renderer)
{
	/* The Shield reports ES 3.2, but exhibits stretched animated models.
	Use the existing ES 3.0 attribute-pointer path for NVIDIA to isolate
	the stream-binding path without changing shaders or node matrices. */
	return (major > 3 || (major == 3 && minor >= 1)) &&
		!android_is_nvidia(vendor, renderer);
}
#else
static BOOL vertex_bindings_supported = TRUE;
#endif

/* ---------- the screen's width

The Xbox screen is 640x480. The native ports can draw a wider one: 480
lines, and as many columns as the display's shape gives. On Android that is
display.screen_width (port_config.c; 640 keeps 4:3); on the desktop, the
display's shape while the game is fullscreen, and 640 in a window. The
game's camera derives its horizontal field of view from the viewport, so the
3D view simply widens. The menus and full-screen overlays are laid out for
640 columns; while they draw (halo_screen_ui_offset), everything shifts right
to center them.

Fullscreen on the desktop also draws at the display's resolution: render
targets the size of the screen get that many pixels (screen_scale), and
viewports, clears and visibility counts are scaled to match, so the game
still works in its 480 lines. The width and the scale change only between
frames, after one is presented (halo_screen_commit). */

#define SCREEN_HEIGHT 480
#define SCREEN_MAXIMUM_WIDTH 1920

/* the width the game draws, 0 until first asked, and how many pixels a
render target the size of the screen has per unit of it */
static long screen_width;
static float screen_scale[2] = { 1.0f, 1.0f };
static long ui_offset;
#define UI_OFFSET ((GLint)ui_offset)

#ifdef HALO_ANDROID
/* The in-game menu's resolution (Display: Original 480p, 720p, 1080p or
Native; port/android/host/host_touch.c host_settings_resolution): the lines
the game's picture has, 0 for the screen's own. Never more than the screen
has, never fewer than the game's 480; the game still works in 480 lines, and
the screen's targets get lines / 480 pixels per unit of them (screen_scale),
as fullscreen on the desktop. The present stretches the picture to the screen
(the menu's upscaler where it is smaller: host_settings_present). A screen
whose size is not known yet keeps the original 480 lines. */
extern int host_settings_resolution(void);

static float screen_lines_scale(long setting, int screen_lines)
{
	long lines;

	if (screen_lines <= 0)
		return 1.0f;
	lines = setting <= 0 ? screen_lines : setting;
	if (lines > screen_lines)
		lines = screen_lines;
	if (lines < SCREEN_HEIGHT)
		lines = SCREEN_HEIGHT;
	return (float)lines / (float)SCREEN_HEIGHT;
}
#endif

static void screen_mode_choose(long *width, float scale[2])
{
#ifdef HALO_ANDROID
	/* the screen's lines as they were when the setting last changed: a
	surface that changes its size while it stays (AAOS's split screen, a
	window dragged) would otherwise make a new set of targets at each size,
	and those are kept (render_target_get) */
	static long chosen_setting = -1;
	static int chosen_lines;
	long setting = host_settings_resolution();
	int drawable_width = 0, drawable_height = 0;

	/* display.screen_width, or 0 for the display's shape, which the app
	passes (port/android/host/host_main.c) */
	const char *display = getenv("HALO_DISPLAY_WIDTH");

	*width = config_integer("display.screen_width");
	if (*width <= 0)
		*width = display ? atol(display) : 640;
	if (*width < 640)
		*width = 640;
	if (*width > 1600)
		*width = 1600;
	*width &= ~1L;
	if (setting != chosen_setting || chosen_lines <= 0)
	{
		platform_video_drawable_size(&drawable_width, &drawable_height);
		if (drawable_height > 0)
		{
			chosen_setting = setting;
			chosen_lines = drawable_height;
		}
	}
	scale[0] = scale[1] = screen_lines_scale(setting, chosen_lines);
	/* no target wider than the GPU's textures may be (OpenGL ES 3.0 asks
	only for 2048) */
	{
		static GLint largest;

		if (largest <= 0 && chosen_lines > 0)
		{
			GLint texture_size = 0, renderbuffer_size = 0;

			glGetIntegerv(GL_MAX_TEXTURE_SIZE, &texture_size);
			glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &renderbuffer_size);
			largest = texture_size < renderbuffer_size ? texture_size : renderbuffer_size;
		}
		if (largest > 0 && *width * scale[0] > (float)largest)
			scale[0] = scale[1] = (float)largest / (float)*width;
	}
#else
	long display_width, display_height;

	*width = 640;
	scale[0] = scale[1] = 1.0f;
	if (platform_screen_mode(&display_width, &display_height) && display_width > 0 && display_height > 0)
	{
		long wanted = (SCREEN_HEIGHT * display_width + display_height / 2) / display_height;

		*width = wanted < 640 ? 640 : wanted > SCREEN_MAXIMUM_WIDTH ? SCREEN_MAXIMUM_WIDTH : wanted & ~1L;
		scale[0] = (float)display_width / (float)*width;
		scale[1] = (float)display_height / (float)SCREEN_HEIGHT;
		/* a display narrower or wider than the game can be: the picture
		keeps its shape and the display blit letterboxes it */
		if (*width != wanted && *width != (wanted & ~1L))
			scale[0] = scale[1] = scale[0] < scale[1] ? scale[0] : scale[1];
	}
#endif
}

long halo_screen_width(void)
{
	if (!screen_width)
	{
		screen_mode_choose(&screen_width, screen_scale);
		platform_log("screen: %ldx%d drawn at %.0fx%.0f", screen_width, SCREEN_HEIGHT,
			screen_width * screen_scale[0], SCREEN_HEIGHT * screen_scale[1]);
	}
	return screen_width;
}

void halo_screen_ui_offset(unsigned char centered)
{
	ui_offset = centered ? (halo_screen_width() - 640) / 2 : 0;
}

/* ---------- state the XDK header's inline functions read and write */

DWORD D3D__RenderState[D3DRS_MAX];
DWORD D3D__TextureState[D3DTSS_MAXSTAGES][D3DTSS_MAX];
WORD *D3D__IndexData;
BYTE D3D__StateBlockDirty[1024];

/* ---------- vertex shaders */

#define VERTEX_SHADER_SIGNATURE 0x76736864UL /* 'vshd' */
#define VERTEX_PROGRAM_SLOTS 136

struct vertex_element
{
	unsigned char reg;
	unsigned char stream;
	unsigned char type;
	unsigned char bytes;
	unsigned short offset;
};

struct vertex_shader_object
{
	unsigned long signature;
	unsigned long id;
	DWORD *instructions;
	unsigned long instruction_count;
	struct vertex_element elements[XGPU_VERTEX_ATTRIBUTE_COUNT];
	unsigned long element_count;
	unsigned long packed_mask;
	/* [0] streams per the declaration, [1] immediate mode (all floats) */
	GLuint shader[2];
#ifdef HALO_ANDROID
	BOOL cpu_checked;
	struct nv2a_cpu_program *cpu_program;
#endif
};

/* ---------- programs */

struct fragment_entry
{
	struct fragment_entry *next;
	unsigned long hash;
	struct nv2a_pixel_shader_key key;
	GLuint shader;
};

/* the uniforms a draw sets besides the vertex constants */
struct draw_uniforms
{
	float viewport_scale[4];
	float viewport_offset[4];
	float point_size;
	float ps_c0[8][4];
	float ps_c1[8][4];
	float ps_final_c0[4];
	float ps_final_c1[4];
	float fog_color[4];
	float fog_parameters[4];
	float alpha_reference;
	float bump_matrix[4][4];
	float bump_luminance[4][4];
	float texture_scale[4][4];
	float screen_offset;
	float texture_lod_bias[4];
};

struct program_entry
{
	struct program_entry *next;
	GLuint vertex_shader;
	GLuint fragment_shader;
	GLuint program;
	GLint constants;
	GLint viewport_scale;
	GLint viewport_offset;
	GLint point_size;
	GLint ps_c0, ps_c1, ps_final_c0, ps_final_c1;
	GLint fog_color, fog_parameters, alpha_reference;
	GLint bump_matrix, bump_luminance, texture_scale;
	GLint texture_lod_bias;
	GLint screen_offset;

	/* the vertex constants c[0..constant_count) the program uses; with
	consecutive locations, a changed range is uploaded by itself */
	unsigned long constant_count;
	BOOL constants_consecutive;
	/* constants_serial at the program's last constant upload (constants_store) */
	unsigned long long constants_serial;
	/* draw_uniforms_serial when the uniforms below were brought up to date */
	unsigned long uniforms_serial;
	/* what the program's other uniforms hold (all ones: unknown) */
	struct draw_uniforms uniforms;
};

#define FRAGMENT_BUCKETS 1024
#define PROGRAM_BUCKETS 1024

static struct fragment_entry *fragment_buckets[FRAGMENT_BUCKETS];
static struct program_entry *program_buckets[PROGRAM_BUCKETS];

/* ---------- render targets */

struct render_target_entry
{
	struct render_target_entry *next;
	/* the next with the same address bucket (render_target_bucket) */
	struct render_target_entry *next_in_bucket;
	struct xgpu_render_target target;
	unsigned long last_rendered;
	/* the screen's size (at the screen's scale): anti-aliased with the
	in-game menu's MSAA (bind_targets) */
	BOOL screen;
	/* the menu's MSAA: the target drawn into a multisampled renderbuffer
	of ms_samples, newer than the texture while ms_dirty (msaa_resolve) */
	GLuint ms_renderbuffer;
	GLsizei ms_samples;
	BOOL ms_dirty;
};

/* every draw looks up its targets and whether its textures are render
targets, of which there are dozens */
#define RENDER_TARGET_BUCKET_COUNT 256

static struct render_target_entry *render_target_buckets[RENDER_TARGET_BUCKET_COUNT];

static struct render_target_entry **render_target_bucket(unsigned long data)
{
	return &render_target_buckets[((data >> 12) ^ (data >> 20)) % RENDER_TARGET_BUCKET_COUNT];
}

struct framebuffer_entry
{
	struct framebuffer_entry *next;
	GLuint color;
	GLuint depth;
	/* 0, or the samples of the in-game menu's MSAA (msaa_samples): color
	and depth are then multisampled renderbuffers, not textures */
	GLsizei samples;
	GLuint framebuffer;
};

static struct render_target_entry *render_targets;
static struct framebuffer_entry *framebuffers;

/* ---------- the device */

#ifdef HALO_ANDROID
/* Mobile drivers (Mali) keep every orphaned copy of a buffer until the GPU
is done with it, so a large buffer orphaned each frame costs its size per
frame in flight and more. Instead each frame streams into the next of a few
smaller buffers, reusing one only once the GPU has finished the frame that
last used it (host_gl_wait_frame). A busy frame streams about 5 MB of
vertices. */
#define STREAM_BUFFER_SIZE (16 * 1024 * 1024)
#define INDEX_BUFFER_SIZE (2 * 1024 * 1024)
#define STREAM_BUFFER_RING 3
#else
#define STREAM_BUFFER_SIZE (32 * 1024 * 1024)
#define INDEX_BUFFER_SIZE (8 * 1024 * 1024)
#endif
#define VISIBILITY_TEST_SLOTS 4096
#ifdef HALO_ANDROID
#define VISIBILITY_QUERY GL_ANY_SAMPLES_PASSED
#define VISIBILITY_ALL_SAMPLES 1000000
/* the most visibility tests a frame read the deferred way (a firefight's
flares are some tens) */
#define VISIBILITY_DEFERRED_TESTS 1024
#else
#define VISIBILITY_QUERY GL_SAMPLES_PASSED
#endif

struct gl_device
{
	D3DPRESENT_PARAMETERS presentation;
	D3DSurface back_buffer;
	D3DSurface depth_buffer;
	D3DSurface *render_target;
	D3DSurface *depth_stencil;
	D3DVIEWPORT8 viewport;
	D3DMATRIX transforms[D3DTS_MAX];
	D3DBaseTexture *textures[D3DTSS_MAXSTAGES];
	D3DPalette *palettes[D3DTSS_MAXSTAGES];
	D3DSHADERCONSTANTMODE shader_constant_mode;

	struct vertex_shader_object *vertex_shader;
	struct vertex_shader_object *program_slots[VERTEX_PROGRAM_SLOTS];
	unsigned long program_address;
	float constants[XGPU_VERTEX_CONSTANT_COUNT][4];
	float viewport_scale[4];
	float viewport_offset[4];

	struct
	{
		DWORD data;
		UINT stride;
	} streams[16];
	/* SetIndices' base vertex: added to every index of an indexed draw (the
	dynamic vertex buffers keep each buffer's vertices at an offset into one
	vertex buffer, and their triangles count from 0: contrails, lightning) */
	UINT base_vertex_index;

	/* the current value of each input register (SetVertexData) */
	float attributes[XGPU_VERTEX_ATTRIBUTE_COUNT][4];
	BOOL immediate_active;
	D3DPRIMITIVETYPE immediate_type;
	float *immediate_vertices;
	unsigned long immediate_count;
	unsigned long immediate_capacity;

	GLuint vertex_array;
	GLuint stream_buffer;
#ifdef HALO_ANDROID
	GLuint stream_buffers[STREAM_BUFFER_RING];
	GLuint index_buffers[STREAM_BUFFER_RING];
	unsigned long buffer_ring;
#endif
	unsigned long stream_offset;
	GLuint index_buffer;
	unsigned long index_offset;
	GLuint samplers[D3DTSS_MAXSTAGES];

	/* Result ID 0 is valid. Keep the unnamed, active query outside the
	result slots so tests 0 and 1 cannot overwrite each other's result. */
	GLuint queries[VISIBILITY_TEST_SLOTS + 1];
	BOOL query_pending[VISIBILITY_TEST_SLOTS];
	/* the pixels each of the game's pixels covered in the test's target
	(render_target_get), which its count is divided by */
	float query_area[VISIBILITY_TEST_SLOTS];
	GLuint active_query;
	BOOL visibility_test_active;
	/* CPU query fallback: keep the last result until a new one is ready,
	so the game does not spin while the GPU finishes the test. */
	GLuint visibility_known[VISIBILITY_TEST_SLOTS];
	BOOL visibility_unread[VISIBILITY_TEST_SLOTS];
#ifdef HALO_ANDROID
	/* with atomic counters: one counter per test, used as a ring; the
	counter a test ended in, per result slot */
	GLuint visibility_counters;
	unsigned long counter_next;
	unsigned long counter_active;
	unsigned long counter_of_slot[VISIBILITY_TEST_SLOTS];
	/* the active test counts samples (not when NVIDIA reads without waiting) */
	BOOL counter_test;
	/* deferred visibility (display.lens_flare_wait false, ES 3.1 other than
	NVIDIA): each frame's tests count into the frame's own counter buffer and
	queries, by stream ring slot, and are read once present() has waited for
	the GPU to finish that frame (host_gl_wait_frame), so the game never waits
	for the GPU; up to 1.1.7 each read waited for the frame so far, which on
	a Mali GPU halved the frame rate in firefights (Dimensity 8300, 12.2026) */
	BOOL visibility_deferred;
	GLuint deferred_counters[STREAM_BUFFER_RING];
	GLuint deferred_queries[STREAM_BUFFER_RING][VISIBILITY_DEFERRED_TESTS];
	/* each test's result slot and the game's pixel area (query_area) */
	DWORD deferred_slot[STREAM_BUFFER_RING][VISIBILITY_DEFERRED_TESTS];
	float deferred_area[STREAM_BUFFER_RING][VISIBILITY_DEFERRED_TESTS];
	unsigned long deferred_count[STREAM_BUFFER_RING];
	/* the active test's number in its frame; VISIBILITY_DEFERRED_TESTS: none */
	unsigned long deferred_active;
#else
	/* each test's latest result, which the GPU writes (as a query buffer)
	when the test's draws are done: the game waits for results at the start
	of the next frame, and a query would stop the CPU there until the GPU
	had caught up */
	GLuint visibility_results_buffer;
	volatile GLuint *visibility_results;
#endif

	unsigned long frame;
	unsigned long next_vertex_shader_id;
	BOOL gl_ready;
	BOOL created;
};

static struct gl_device device;

/* debug.gpu_stats prints these once a second */
static struct
{
	unsigned long draws, immediate_draws, clears, presents;
	unsigned long skipped_no_program, skipped_no_target, skipped_link;
	unsigned long target_changes;
	/* vertex and index bytes drawn from the mirror, and streamed */
	unsigned long mirrored_bytes, streamed_bytes;
} stats;

static D3DDevice *device_pointer(void)
{
	return (D3DDevice *)&device;
}

static float dword_to_float(DWORD value)
{
	union { DWORD d; float f; } u;

	u.d = value;
	return u.f;
}

static void color_to_vec4(D3DCOLOR color, float *out)
{
	out[0] = ((color >> 16) & 0xff) / 255.0f;
	out[1] = ((color >> 8) & 0xff) / 255.0f;
	out[2] = (color & 0xff) / 255.0f;
	out[3] = ((color >> 24) & 0xff) / 255.0f;
}

/* ---------- debugging settings, read once (gl_initialize) */

static struct
{
	/* debug.gpu_skip_vertex_shaders "<id>,<id>..." drops draws by vertex
	shader, for finding which pass produces something (port_config.c) */
	const char *skip_vertex_shaders;
	const char *dump_shaders;
	BOOL statistics;
} debug_settings;

/* ---------- GL state cache

Consecutive draws share most of their state, but each sets all of it: the
setters here skip the call when GL already holds the value. Code that
changes GL state behind the cache's back (clears, presentation, texture
uploads, render target and framebuffer creation) calls
xgpu_gl_state_invalidate, after which every value is set again. Unknown
values are all ones, which no real value matches (floats become NaN, which
compares unequal to everything). */

/* OpenGL ES 3.1 and desktop GL 4.3 vertex bindings: an attribute's format and the binding it
reads from are set apart from where the binding's data is (state_vertex_buffer,
state_attribute_format). A draw's streams move every draw - the streamed ones
into the ring at a new offset, the mirrored ones by their first vertex - and
with glVertexAttribPointer that was every attribute set again, some ten calls a
draw and 3,000 to 12,000 a frame on the Switch, each making the driver check the
whole vertex setup at the next draw. With bindings it is one call a stream; the
attributes' formats stay as they were. One binding per Direct3D stream (16, the
least ES 3.1 allows); immediate mode's single buffer uses binding 0. */
#define VERTEX_BINDING_COUNT 16

struct attribute_format
{
	GLuint binding;
	GLint size;
	GLenum type;
	GLboolean normalized;
	GLboolean integer;
	GLuint relative_offset;
};

struct vertex_binding
{
	GLuint buffer;
	unsigned long offset;
	GLsizei stride;
};
struct attribute_pointer
{
	GLuint buffer;
	GLint size;
	GLenum type;
	GLboolean normalized;
	GLboolean integer;
	GLsizei stride;
	unsigned long offset;
};

static struct
{
	GLuint program;
	GLuint framebuffer;
	GLint viewport[4];
	GLint scissor[4];
	float depth_range[2];
	unsigned char depth_test, stencil_test, blend, cull_face, offset_fill, offset_line;
	unsigned char scissor_test;
	GLenum depth_function;
	unsigned char depth_mask;
	GLenum stencil_function;
	GLint stencil_reference;
	GLuint stencil_value_mask;
	GLenum stencil_operations[3];
	GLuint stencil_write_mask;
	GLenum blend_source, blend_destination, blend_equation;
	float blend_color[4];
	unsigned char color_mask;
	GLenum front_face, cull_mode, polygon_mode;
	float polygon_offset[2];
	GLenum active_texture;
	/* per unit: the GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP and GL_TEXTURE_3D
	bindings */
	GLuint textures[D3DTSS_MAXSTAGES][3];
	GLuint samplers[D3DTSS_MAXSTAGES];
	GLuint array_buffer;
	GLuint element_array_buffer;
	unsigned char attribute_enabled[XGPU_VERTEX_ATTRIBUTE_COUNT];
	struct attribute_format attribute_formats[XGPU_VERTEX_ATTRIBUTE_COUNT];
	struct vertex_binding vertex_bindings[VERTEX_BINDING_COUNT];
	struct attribute_pointer attribute_pointers[XGPU_VERTEX_ATTRIBUTE_COUNT];
	/* a disabled attribute's value; kind 1 is the integer zero */
	unsigned char attribute_value_kind[XGPU_VERTEX_ATTRIBUTE_COUNT];
	float attribute_values[XGPU_VERTEX_ATTRIBUTE_COUNT][4];
} gl_state;

void xgpu_gl_state_invalidate(void)
{
	memset(&gl_state, 0xff, sizeof(gl_state));
}

static void state_enable(unsigned char *shadow, GLenum capability, BOOL enabled)
{
	unsigned char value = enabled ? 1 : 0;

	if (*shadow == value)
		return;
	*shadow = value;
	if (value)
		glEnable(capability);
	else
		glDisable(capability);
}

static void state_program(GLuint program)
{
	if (gl_state.program != program)
	{
		gl_state.program = program;
		glUseProgram(program);
	}
}

static void state_framebuffer(GLuint framebuffer)
{
	if (gl_state.framebuffer != framebuffer)
	{
		gl_state.framebuffer = framebuffer;
		glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	}
}

static void state_texture(int unit, GLenum target, GLuint texture)
{
	int slot = target == GL_TEXTURE_CUBE_MAP ? 1 : target == GL_TEXTURE_3D ? 2 : 0;

	if (gl_state.textures[unit][slot] == texture)
		return;
	if (gl_state.active_texture != GL_TEXTURE0 + (GLenum)unit)
	{
		gl_state.active_texture = GL_TEXTURE0 + (GLenum)unit;
		glActiveTexture(gl_state.active_texture);
	}
	gl_state.textures[unit][slot] = texture;
	glBindTexture(target, texture);
}

static void state_sampler(int unit, GLuint sampler)
{
	if (gl_state.samplers[unit] != sampler)
	{
		gl_state.samplers[unit] = sampler;
		glBindSampler((GLuint)unit, sampler);
	}
}

static void state_array_buffer(GLuint buffer)
{
	if (gl_state.array_buffer != buffer)
	{
		gl_state.array_buffer = buffer;
		glBindBuffer(GL_ARRAY_BUFFER, buffer);
	}
}

static void state_element_array_buffer(GLuint buffer)
{
	if (gl_state.element_array_buffer != buffer)
	{
		gl_state.element_array_buffer = buffer;
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffer);
	}
}

/* where binding's data starts, and its stride (a stride of 0 is the same
element for every vertex, as Direct3D means it: glVertexAttribPointer took 0 as
tightly packed) */
static void state_vertex_buffer(GLuint binding, GLuint buffer, unsigned long offset, GLsizei stride)
{
	struct vertex_binding *bound = &gl_state.vertex_bindings[binding];

	if (bound->buffer == buffer && bound->offset == offset && bound->stride == stride)
		return;
	glBindVertexBuffer(binding, buffer, (GLintptr)offset, stride);
	bound->buffer = buffer;
	bound->offset = offset;
	bound->stride = stride;
}

/* the attribute's format, at relative_offset into each of binding's vertices */
static void state_attribute_format(GLuint index, GLuint binding, GLint size, GLenum type, GLboolean normalized,
	BOOL integer, GLuint relative_offset)
{
	struct attribute_format *format = &gl_state.attribute_formats[index];
	GLboolean is_integer = integer ? GL_TRUE : GL_FALSE;

	if (gl_state.attribute_enabled[index] != 1)
	{
		gl_state.attribute_enabled[index] = 1;
		glEnableVertexAttribArray(index);
	}
	if (format->size != size || format->type != type || format->normalized != normalized ||
		format->integer != is_integer || format->relative_offset != relative_offset)
	{
		if (integer)
			glVertexAttribIFormat(index, size, type, relative_offset);
		else
			glVertexAttribFormat(index, size, type, normalized, relative_offset);
		format->size = size;
		format->type = type;
		format->normalized = normalized;
		format->integer = is_integer;
		format->relative_offset = relative_offset;
	}
	if (format->binding != binding)
	{
		glVertexAttribBinding(index, binding);
		format->binding = binding;
	}
}
static void state_attribute_pointer(GLuint index, GLuint buffer, GLint size, GLenum type, GLboolean normalized,
	BOOL integer, GLsizei stride, unsigned long offset)
{
	struct attribute_pointer *pointer = &gl_state.attribute_pointers[index];

	if (gl_state.attribute_enabled[index] != 1)
	{
		gl_state.attribute_enabled[index] = 1;
		glEnableVertexAttribArray(index);
	}
	if (pointer->buffer == buffer && pointer->size == size && pointer->type == type &&
		pointer->normalized == normalized && pointer->integer == (integer ? GL_TRUE : GL_FALSE) &&
		pointer->stride == stride && pointer->offset == offset)
	{
		return;
	}
	state_array_buffer(buffer);
	if (integer)
		glVertexAttribIPointer(index, size, type, stride, (const void *)offset);
	else
		glVertexAttribPointer(index, size, type, normalized, stride, (const void *)offset);
	pointer->buffer = buffer;
	pointer->size = size;
	pointer->type = type;
	pointer->normalized = normalized;
	pointer->integer = integer ? GL_TRUE : GL_FALSE;
	pointer->stride = stride;
	pointer->offset = offset;
}

/* disables the attribute, which then reads value, or the integer zero */
static void state_attribute_value(GLuint index, const float *value)
{
	unsigned char kind = value ? 0 : 1;

	if (gl_state.attribute_enabled[index] != 0)
	{
		gl_state.attribute_enabled[index] = 0;
		glDisableVertexAttribArray(index);
	}
	if (gl_state.attribute_value_kind[index] == kind &&
		(!value || !memcmp(gl_state.attribute_values[index], value, sizeof(gl_state.attribute_values[index]))))
	{
		return;
	}
	gl_state.attribute_value_kind[index] = kind;
	if (value)
	{
		memcpy(gl_state.attribute_values[index], value, sizeof(gl_state.attribute_values[index]));
		glVertexAttrib4fv(index, value);
	}
	else
	{
		glVertexAttribI4ui(index, 0, 0, 0, 0);
	}
}

/* ---------- vertical blank emulation */

#define VERTICAL_BLANK_NANOSECONDS (1000000000L / 60)

static pthread_mutex_t vertical_blank_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vertical_blank_condition = PTHREAD_COND_INITIALIZER;
static D3DCALLBACK vertical_blank_callback;
static unsigned long vertical_blank_count;
static volatile unsigned int flip_count;
static unsigned long pending_flips;
static BOOL vertical_blank_thread_started = FALSE;

static void *vertical_blank_thread(void *unused)
{
	struct timespec next;

	(void)unused;
	clock_gettime(CLOCK_MONOTONIC, &next);
	for (;;)
	{
		D3DCALLBACK callback;

		next.tv_nsec += VERTICAL_BLANK_NANOSECONDS;
		if (next.tv_nsec >= 1000000000L)
		{
			next.tv_nsec -= 1000000000L;
			next.tv_sec++;
		}
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);

		pthread_mutex_lock(&vertical_blank_lock);
		vertical_blank_count++;
		/* a presented frame becomes visible at the next vertical blank */
		if (pending_flips)
		{
			pending_flips--;
			flip_count++;
		}
		callback = vertical_blank_callback;
		pthread_cond_broadcast(&vertical_blank_condition);
		pthread_mutex_unlock(&vertical_blank_lock);

		if (callback)
			callback(0);
	}
	return NULL;
}

static void vertical_blank_start(void)
{
	pthread_mutex_lock(&vertical_blank_lock);
	if (!vertical_blank_thread_started)
	{
		pthread_t thread;

		if (pthread_create(&thread, NULL, vertical_blank_thread, NULL) == 0)
		{
			pthread_detach(thread);
			vertical_blank_thread_started = TRUE;
		}
		else
		{
			platform_log("cannot start the vertical blank thread");
		}
	}
	pthread_mutex_unlock(&vertical_blank_lock);
}

/* replaces main/d3d_intimacy.cpp, which reads the counter out of the Xbox
Direct3D runtime's private device structure */
volatile unsigned int *d3d_find_flipcount(void)
{
	return &flip_count;
}

void WINAPI D3DDevice_SetVerticalBlankCallback(D3DCALLBACK callback)
{
	pthread_mutex_lock(&vertical_blank_lock);
	vertical_blank_callback = callback;
	pthread_mutex_unlock(&vertical_blank_lock);
	vertical_blank_start();
}

void WINAPI D3DDevice_BlockUntilVerticalBlank(void)
{
	unsigned long count;

	vertical_blank_start();
	pthread_mutex_lock(&vertical_blank_lock);
	count = vertical_blank_count;
	while (vertical_blank_count == count)
		pthread_cond_wait(&vertical_blank_condition, &vertical_blank_lock);
	pthread_mutex_unlock(&vertical_blank_lock);
}

/* ---------- GL helpers */

#ifdef HALO_ANDROID
/* ---------- hitches (Android)

A frame that takes long is logged with what it spent its time on: shaders
compiled, programs linked or read from the disk cache, textures uploaded
(a player's Helio G96 with a Mali-G57 froze shortly in firefights,
10.12.2026). */
struct xgpu_hitch_stats xgpu_hitch;
/* this frame's visibility tests (lens flares) and the time spent reading
them, for the frame rate line (hitch_frame) */
static unsigned long visibility_frame_tests;
static double visibility_frame_ms;
/* where a frame's time went, for the frame detail line (hitch_frame): the
times (hitch_now) the last present returned, this frame drew first and its
present began, and what present waited for; firefights on a Mali-G615 ran
at 15 frames a second with no shader or texture work (12.2026) */
static struct
{
	double previous_exit, first_draw, present_entry;
	double swap_ms, gpu_wait_ms, pacing_ms;
	unsigned long flushes, copies;
} frame_profile;
/* dsound_sdl.c: the game's waits for the mixer and its sound packets decoded */
extern double dsound_profile_wait_ms, dsound_profile_decode_ms;
extern unsigned long dsound_profile_waits, dsound_profile_packets;

static double hitch_now(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return (double)now.tv_sec * 1000.0 + (double)now.tv_nsec / 1000000.0;
}

double xgpu_hitch_clock(void)
{
	return hitch_now();
}

/* once a presented frame: log the last one if it took more than 100 ms,
and every ten seconds the frame rate when it was under 25 a second, with
the lens flare tests read (a frame of 66 ms is no hitch, and 15 frames a
second in firefights were reported from a Dimensity 8300, 12.2026) */
static void hitch_frame(void)
{
	static double last, last_log, window_start, window_slowest, window_visibility_ms;
	static double window_before_ms, window_drawing_ms, window_present_ms, window_swap_ms, window_gpu_ms, window_sound_ms;
	static unsigned long window_frames, window_tests, window_draws;
	static unsigned long last_draws, last_immediate, last_clears, last_targets, last_streamed;
	double now = hitch_now(), took = last > 0.0 ? now - last : 0.0;
	double before = 0.0, drawing = 0.0, presenting = now - frame_profile.present_entry;
	double sound_ms = dsound_profile_wait_ms + dsound_profile_decode_ms;
	unsigned long draws = stats.draws >= last_draws ? stats.draws - last_draws : stats.draws;
	unsigned long immediate = stats.immediate_draws >= last_immediate ? stats.immediate_draws - last_immediate : stats.immediate_draws;
	unsigned long clears = stats.clears >= last_clears ? stats.clears - last_clears : stats.clears;
	unsigned long targets = stats.target_changes >= last_targets ? stats.target_changes - last_targets : stats.target_changes;
	unsigned long streamed = stats.streamed_bytes >= last_streamed ? stats.streamed_bytes - last_streamed : stats.streamed_bytes;

	if (frame_profile.previous_exit > 0.0)
	{
		double drawn_from = frame_profile.first_draw > 0.0 ? frame_profile.first_draw : frame_profile.present_entry;

		before = drawn_from - frame_profile.previous_exit;
		drawing = frame_profile.present_entry - drawn_from;
	}
	last_draws = stats.draws;
	last_immediate = stats.immediate_draws;
	last_clears = stats.clears;
	last_targets = stats.target_changes;
	last_streamed = stats.streamed_bytes;
	if (took > 50.0 && now - last_log > 1000.0)
		platform_log("frame detail: %.0f ms: %.0f waiting for the display before, %.0f the game before its first draw, "
			"%.0f drawing (%lu draws, %lu immediate, %lu clears, %lu target changes, %lu copies, %lu flushes, %lu KB streamed, "
			"%lu lens flare tests), %.0f presenting (swap %.0f, GPU wait %.0f); sound %lu packets decoded (%.1f ms), "
			"%lu waits for the mixer (%.1f ms)",
			took, frame_profile.pacing_ms, before, drawing, draws, immediate, clears, targets, frame_profile.copies,
			frame_profile.flushes, streamed / 1024, visibility_frame_tests, presenting, frame_profile.swap_ms,
			frame_profile.gpu_wait_ms, dsound_profile_packets, dsound_profile_decode_ms, dsound_profile_waits,
			dsound_profile_wait_ms);

	if (took > 1000.0 || window_start <= 0.0)
	{
		/* a pause (the menu, the app in the background) starts over */
		window_start = now;
		window_frames = window_tests = window_draws = 0;
		window_slowest = window_visibility_ms = 0.0;
		window_before_ms = window_drawing_ms = window_present_ms = window_swap_ms = window_gpu_ms = window_sound_ms = 0.0;
	}
	else
	{
		window_frames++;
		window_tests += visibility_frame_tests;
		window_visibility_ms += visibility_frame_ms;
		window_draws += draws;
		window_before_ms += before;
		window_drawing_ms += drawing;
		window_present_ms += presenting;
		window_swap_ms += frame_profile.swap_ms;
		window_gpu_ms += frame_profile.gpu_wait_ms;
		window_sound_ms += sound_ms;
		if (took > window_slowest)
			window_slowest = took;
		if (now - window_start >= 10000.0)
		{
			double rate = window_frames * 1000.0 / (now - window_start);

			if (rate < 25.0 || window_slowest > 50.0)
				platform_log("frame rate: %.1f a second over the last %.0f s (slowest frame %.0f ms); a frame on average: "
					"%.1f ms the game before drawing, %.1f drawing (%.0f draws), %.1f presenting (swap %.1f, GPU wait %.1f), "
					"%.2f sound; %.1f lens flare tests, %.2f ms reading them (%s)",
					rate, (now - window_start) / 1000.0, window_slowest,
					window_before_ms / window_frames, window_drawing_ms / window_frames,
					(double)window_draws / window_frames, window_present_ms / window_frames,
					window_swap_ms / window_frames, window_gpu_ms / window_frames, window_sound_ms / window_frames,
					(double)window_tests / window_frames, window_visibility_ms / window_frames,
					device.visibility_deferred ? "once the GPU is done" : "waiting for the GPU");
			window_start = now;
			window_frames = window_tests = window_draws = 0;
			window_slowest = window_visibility_ms = 0.0;
			window_before_ms = window_drawing_ms = window_present_ms = window_swap_ms = window_gpu_ms = window_sound_ms = 0.0;
		}
	}
	visibility_frame_tests = 0;
	visibility_frame_ms = 0.0;
	frame_profile.first_draw = 0.0;
	frame_profile.swap_ms = frame_profile.gpu_wait_ms = 0.0;
	frame_profile.flushes = frame_profile.copies = 0;
	dsound_profile_wait_ms = dsound_profile_decode_ms = 0.0;
	dsound_profile_waits = dsound_profile_packets = 0;

	if (took > 50.0 && now - last_log > 1000.0)
	{
		last_log = now;
		platform_log("hitch: a frame took %.0f ms: %lu shaders compiled (%.0f ms), %lu programs linked (%.0f ms), "
			"%lu from the shader cache, %lu textures uploaded (%.0f ms, %lu KB, %lu decoded on the CPU)",
			took, xgpu_hitch.shaders, xgpu_hitch.shader_ms, xgpu_hitch.links, xgpu_hitch.link_ms,
			xgpu_hitch.cached, xgpu_hitch.textures, xgpu_hitch.texture_ms, xgpu_hitch.texture_bytes / 1024,
			xgpu_hitch.decoded);
	}
	last = now;
	memset(&xgpu_hitch, 0, sizeof(xgpu_hitch));
}
#endif

static GLuint compile_shader(GLenum type, const char *source, const char *what)
{
	GLuint shader = glCreateShader(type);
	GLint status = 0;
#ifdef HALO_ANDROID
	double start = hitch_now();
	extern void program_cache_source(GLuint shader, const char *source);
#endif

	glShaderSource(shader, 1, &source, NULL);
	glCompileShader(shader);
	glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
#ifdef HALO_ANDROID
	xgpu_hitch.shaders++;
	xgpu_hitch.shader_ms += hitch_now() - start;
#endif
	if (!status)
	{
		char log[4096];

		glGetShaderInfoLog(shader, sizeof(log), NULL, log);
		platform_log("cannot compile the %s shader:\n%s\n%s", what, log, source);
		glDeleteShader(shader);
		return 0;
	}
#ifdef HALO_ANDROID
	program_cache_source(shader, source);
#endif
	return shader;
}

#ifdef HALO_ANDROID
/* ---------- the shader program cache on disk (Android)

A program is linked the first time a draw needs its pair of shaders, which
on a Mali GPU stalls the frame (a new effect in a firefight). Each program
linked is kept as the driver's binary (glGetProgramBinary) in
shader_cache/ in the data root, named after its two shaders' sources and
the GPU and driver; the next time it is read back (glProgramBinary) instead
of linked. A binary the driver no longer takes (a driver update) is linked
again and replaced; one whose data does not match its hash (a write cut
short) is not given to the driver. display.shader_cache false turns it off:
upstream keeps OpenGL ES's binaries out (not all its drivers' are to be
trusted), and Android's own cache (EGL's blob cache) is small; the hitch
lines (hitch_frame) say whether links are what stalls a device. */
#define PROGRAM_CACHE_VERSION 2
#define PROGRAM_CACHE_SHADERS 32768
#define PROGRAM_CACHE_MAGIC 0x42505348UL /* "HSPB" */

static struct
{
	BOOL checked, enabled;
	unsigned long long device;
	char directory[512];
	unsigned long loaded, saved, refused;
} program_cache;
/* a cache file's start, then the binary */
struct program_cache_header
{
	unsigned long magic, format, length;
	unsigned long long data_hash;
};
/* the source hash of each shader object the renderer compiled (0 unknown) */
static unsigned long long program_cache_shader_hashes[PROGRAM_CACHE_SHADERS];

static unsigned long long fnv64(unsigned long long hash, const char *text)
{
	const unsigned char *bytes = (const unsigned char *)(text ? text : "");

	while (*bytes)
		hash = (hash ^ *bytes++) * 1099511628211ULL;
	return hash;
}

static unsigned long long program_cache_data_hash(const void *data, unsigned long size)
{
	const unsigned char *bytes = data;
	unsigned long long hash = 14695981039346656037ULL;

	while (size--)
		hash = (hash ^ *bytes++) * 1099511628211ULL;
	return hash;
}

void program_cache_source(GLuint shader, const char *source)
{
	if (shader < PROGRAM_CACHE_SHADERS)
		program_cache_shader_hashes[shader] = fnv64(14695981039346656037ULL, source) | 1;
}

static BOOL program_cache_ready(void)
{
	extern const char *platform_data_root(void);
	GLint formats = 0;
	char version[32];

	if (program_cache.checked)
		return program_cache.enabled;
	program_cache.checked = TRUE;
	if (!config_boolean("display.shader_cache"))
		return FALSE;
	glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
	if (formats <= 0)
	{
		platform_log("shader cache: the driver keeps no program binaries; programs are linked each run");
		return FALSE;
	}
	snprintf(version, sizeof(version), "%d", PROGRAM_CACHE_VERSION);
	program_cache.device = fnv64(fnv64(fnv64(fnv64(14695981039346656037ULL, version),
		(const char *)glGetString(GL_VENDOR)), (const char *)glGetString(GL_RENDERER)),
		(const char *)glGetString(GL_VERSION));
	snprintf(program_cache.directory, sizeof(program_cache.directory), "%s/shader_cache", platform_data_root());
	posix_make_directory(program_cache.directory);
	program_cache.enabled = TRUE;
	platform_log("shader cache: %s (%d binary formats)", program_cache.directory, (int)formats);
	return TRUE;
}

static unsigned long long program_cache_key(GLuint vertex_shader, GLuint fragment_shader)
{
	unsigned long long vertex, fragment;

	if (vertex_shader >= PROGRAM_CACHE_SHADERS || fragment_shader >= PROGRAM_CACHE_SHADERS)
		return 0;
	vertex = program_cache_shader_hashes[vertex_shader];
	fragment = program_cache_shader_hashes[fragment_shader];
	if (!vertex || !fragment || !program_cache_ready())
		return 0;
	return ((program_cache.device ^ vertex) * 1099511628211ULL ^ fragment) * 1099511628211ULL | 1;
}

static void program_cache_path(unsigned long long key, char *path, size_t size)
{
	snprintf(path, size, "%s/%016llx.bin", program_cache.directory, key);
}

/* the program from its binary on disk; FALSE (and the file gone) when there
is none or the driver refuses it */
static BOOL program_cache_load(GLuint program, unsigned long long key)
{
	char path[600];
	struct program_cache_header header;
	void *binary;
	FILE *file;
	GLint status = 0;
	BOOL ok = FALSE;

	program_cache_path(key, path, sizeof(path));
	if ((file = fopen(path, "rb")) == NULL)
		return FALSE;
	if (fread(&header, sizeof(header), 1, file) == 1 && header.magic == PROGRAM_CACHE_MAGIC &&
		header.length > 0 && header.length < 16UL * 1024 * 1024 && (binary = malloc(header.length)) != NULL)
	{
		if (fread(binary, header.length, 1, file) == 1 &&
			program_cache_data_hash(binary, header.length) == header.data_hash)
		{
			glProgramBinary(program, (GLenum)header.format, binary, (GLsizei)header.length);
			glGetProgramiv(program, GL_LINK_STATUS, &status);
			ok = status != 0;
		}
		free(binary);
	}
	fclose(file);
	if (ok)
		program_cache.loaded++;
	else
	{
		program_cache.refused++;
		remove(path);
	}
	return ok;
}

static void program_cache_save(GLuint program, unsigned long long key)
{
	char path[600], temporary[620];
	struct program_cache_header header;
	GLint length = 0;
	GLenum format = 0;
	void *binary;
	FILE *file;

	glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
	if (length <= 0 || (binary = malloc((size_t)length)) == NULL)
		return;
	glGetProgramBinary(program, length, &length, &format, binary);
	if (length > 0)
	{
		program_cache_path(key, path, sizeof(path));
		snprintf(temporary, sizeof(temporary), "%s.part", path);
		if ((file = fopen(temporary, "wb")) != NULL)
		{
			BOOL written;

			header.magic = PROGRAM_CACHE_MAGIC;
			header.format = (unsigned long)format;
			header.length = (unsigned long)length;
			header.data_hash = program_cache_data_hash(binary, (unsigned long)length);
			written = fwrite(&header, sizeof(header), 1, file) == 1 && fwrite(binary, (size_t)length, 1, file) == 1;
			written = fclose(file) == 0 && written;
			if (written && rename(temporary, path) == 0)
				program_cache.saved++;
			else
				remove(temporary);
		}
	}
	free(binary);
	if ((program_cache.saved + program_cache.loaded) % 100 == 1)
		platform_log("shader cache: %lu programs read, %lu linked and kept, %lu refused (relinked)",
			program_cache.loaded, program_cache.saved, program_cache.refused);
}

/* ---------- shaders warmed up as a level loads (Android)

The renderer's shaders come from the NVIDIA state of a draw, so which ones a
level needs is known only once it draws. Each shader compiled for a draw is
kept by its source in shader_cache/sources/, and each program a level links
is noted (its two shaders' source hashes) in shader_cache/levels/, one file
per level, added to as the level is played. As a level loads
(halo_shader_map_loaded) the programs it used before are compiled and
linked, read from the program cache where they are, so a firefight no
longer stops for them. Shaders with the same source are one shader object
(shader_shared), so the draws find what the warm-up made. display.shader_cache
false turns this off too. */
#define SHARED_SHADER_BUCKETS 1024
#define SHADER_WARM_PAIRS 4096

struct shared_shader
{
	struct shared_shader *next;
	unsigned long long hash;
	GLenum type;
	GLuint shader;
};

static struct shared_shader *shared_shader_buckets[SHARED_SHADER_BUCKETS];
static struct
{
	BOOL directories;
	/* the current level's list of programs; empty: none */
	char list[640];
	unsigned long long pairs[SHADER_WARM_PAIRS][2];
	unsigned long count;
} shader_warm;

static BOOL shader_warm_ready(void)
{
	if (!program_cache_ready())
		return FALSE;
	if (!shader_warm.directories)
	{
		char path[600];

		snprintf(path, sizeof(path), "%s/sources", program_cache.directory);
		posix_make_directory(path);
		snprintf(path, sizeof(path), "%s/levels", program_cache.directory);
		posix_make_directory(path);
		shader_warm.directories = TRUE;
	}
	return TRUE;
}

static void shader_source_path(GLenum type, unsigned long long hash, char *path, size_t size)
{
	snprintf(path, size, "%s/sources/%016llx.%s", program_cache.directory, hash,
		type == GL_VERTEX_SHADER ? "vs" : "fs");
}

static void shader_source_save(GLenum type, unsigned long long hash, const char *source)
{
	char path[640], temporary[660];
	size_t length = strlen(source);
	FILE *file;
	BOOL written;

	shader_source_path(type, hash, path, sizeof(path));
	if ((file = fopen(path, "rb")) != NULL)
	{
		fclose(file);
		return;
	}
	snprintf(temporary, sizeof(temporary), "%s.part", path);
	if ((file = fopen(temporary, "wb")) == NULL)
		return;
	written = fwrite(source, 1, length, file) == length;
	written = fclose(file) == 0 && written;
	if (!written || rename(temporary, path) != 0)
		remove(temporary);
}

/* a kept source, NULL when there is none or it does not match its hash */
static char *shader_source_load(GLenum type, unsigned long long hash)
{
	char path[640];
	char *source = NULL;
	long length;
	FILE *file;

	shader_source_path(type, hash, path, sizeof(path));
	if ((file = fopen(path, "rb")) == NULL)
		return NULL;
	if (fseek(file, 0, SEEK_END) == 0 && (length = ftell(file)) > 0 && length < 1024L * 1024 &&
		fseek(file, 0, SEEK_SET) == 0 && (source = malloc((size_t)length + 1)) != NULL)
	{
		BOOL ok = fread(source, (size_t)length, 1, file) == 1;

		source[length] = 0;
		if (!ok || (fnv64(14695981039346656037ULL, source) | 1) != hash)
		{
			free(source);
			source = NULL;
		}
	}
	fclose(file);
	return source;
}

/* the shader compiled from source, one object for each source (the
renderer's draw shaders only: they are never deleted) */
static GLuint shader_shared(GLenum type, const char *source, const char *what)
{
	unsigned long long hash = fnv64(14695981039346656037ULL, source) | 1;
	struct shared_shader **bucket = &shared_shader_buckets[hash % SHARED_SHADER_BUCKETS];
	struct shared_shader *entry;
	GLuint shader;

	for (entry = *bucket; entry; entry = entry->next)
	{
		if (entry->hash == hash && entry->type == type)
			return entry->shader;
	}
	shader = compile_shader(type, source, what);
	if (!shader)
		return 0;
	if ((entry = calloc(1, sizeof(*entry))) != NULL)
	{
		entry->hash = hash;
		entry->type = type;
		entry->shader = shader;
		entry->next = *bucket;
		*bucket = entry;
	}
	if (shader_warm_ready())
		shader_source_save(type, hash, source);
	return shader;
}

static BOOL shader_warm_known(unsigned long long vertex, unsigned long long fragment)
{
	unsigned long index;

	for (index = 0; index < shader_warm.count; index++)
	{
		if (shader_warm.pairs[index][0] == vertex && shader_warm.pairs[index][1] == fragment)
			return TRUE;
	}
	return FALSE;
}

/* a program the current level linked, added to its list */
static void shader_warm_note(unsigned long long vertex, unsigned long long fragment)
{
	FILE *file;

	if (!shader_warm.list[0] || !vertex || !fragment || shader_warm.count >= SHADER_WARM_PAIRS ||
		shader_warm_known(vertex, fragment))
		return;
	shader_warm.pairs[shader_warm.count][0] = vertex;
	shader_warm.pairs[shader_warm.count][1] = fragment;
	shader_warm.count++;
	if ((file = fopen(shader_warm.list, "a")) != NULL)
	{
		fprintf(file, "%016llx %016llx\n", vertex, fragment);
		fclose(file);
	}
}

/* the shader with this source hash, compiled from its kept source */
static GLuint shader_warm_shader(GLenum type, unsigned long long hash)
{
	struct shared_shader *entry;
	char *source;
	GLuint shader;

	for (entry = shared_shader_buckets[hash % SHARED_SHADER_BUCKETS]; entry; entry = entry->next)
	{
		if (entry->hash == hash && entry->type == type)
			return entry->shader;
	}
	if ((source = shader_source_load(type, hash)) == NULL)
		return 0;
	shader = shader_shared(type, source, "warmed up");
	free(source);
	return shader;
}
#else
#define shader_shared(type, source, what) compile_shader(type, source, what)
#endif

#ifndef HALO_ANDROID
static void GLAPIENTRY gl_debug_callback(GLenum source, GLenum type, GLuint id, GLenum severity,
	GLsizei length, const GLchar *message, const void *user)
{
	(void)source; (void)id; (void)length; (void)user;
	if (severity != GL_DEBUG_SEVERITY_NOTIFICATION)
		platform_log("GL %s: %s", type == GL_DEBUG_TYPE_ERROR ? "error" : "debug", message);
}
#endif

/* ---------- render targets */

static void surface_dimensions(const D3DSurface *surface, unsigned long *width, unsigned long *height, BOOL *depth)
{
	struct xgpu_texture_description description;
	DWORD format;

	xgpu_texture_describe(surface->Format, surface->Size, &description);
	*width = description.width;
	*height = description.height;
	format = description.format;
	*depth = format == D3DFMT_D24S8 || format == D3DFMT_F24S8 || format == D3DFMT_D16 || format == D3DFMT_F16 ||
		format == D3DFMT_LIN_D24S8 || format == D3DFMT_LIN_F24S8 || format == D3DFMT_LIN_D16 || format == D3DFMT_LIN_F16;
}

/* the targets render_target_get found last, by what it found them from:
each draw asks again for the same two (bind_targets) */
#define RECENT_RENDER_TARGET_COUNT 4

static struct
{
	DWORD data, format, size;
	long screen_width;
	float scale[2];
	struct render_target_entry *entry;
} recent_render_targets[RECENT_RENDER_TARGET_COUNT];
static unsigned long recent_render_target_next;

static struct render_target_entry *render_target_remember(const D3DSurface *surface, long screen,
	struct render_target_entry *entry)
{
	unsigned long slot = recent_render_target_next++ % RECENT_RENDER_TARGET_COUNT;

	recent_render_targets[slot].data = surface->Data;
	recent_render_targets[slot].format = surface->Format;
	recent_render_targets[slot].size = surface->Size;
	recent_render_targets[slot].screen_width = screen;
	recent_render_targets[slot].scale[0] = screen_scale[0];
	recent_render_targets[slot].scale[1] = screen_scale[1];
	recent_render_targets[slot].entry = entry;
	return entry;
}

static struct render_target_entry *render_target_get(const D3DSurface *surface)
{
	struct render_target_entry *entry;
	unsigned long width, height, slot;
	long screen;
	BOOL depth, screen_sized = FALSE;

	if (!surface || !surface->Data)
		return NULL;
	float scale[2] = { 1.0f, 1.0f };

	/* (the entries are never freed) */
	screen = halo_screen_width();
	for (slot = 0; slot < RECENT_RENDER_TARGET_COUNT; slot++)
	{
		if (recent_render_targets[slot].entry && recent_render_targets[slot].data == surface->Data &&
			recent_render_targets[slot].format == surface->Format && recent_render_targets[slot].size == surface->Size &&
			recent_render_targets[slot].screen_width == screen && recent_render_targets[slot].scale[0] == screen_scale[0] &&
			recent_render_targets[slot].scale[1] == screen_scale[1])
		{
			return recent_render_targets[slot].entry;
		}
	}
	surface_dimensions(surface, &width, &height, &depth);
	/* the screen's targets are drawn at the screen's scale */
	if (width == (unsigned long)halo_screen_width() && height == SCREEN_HEIGHT)
	{
		scale[0] = screen_scale[0];
		scale[1] = screen_scale[1];
		screen_sized = TRUE;
	}
	for (entry = *render_target_bucket(surface->Data); entry; entry = entry->next_in_bucket)
	{
		if (entry->target.data == surface->Data && entry->target.width == width &&
			entry->target.height == height && entry->target.depth == depth &&
			entry->target.scale[0] == scale[0] && entry->target.scale[1] == scale[1])
		{
			return render_target_remember(surface, screen, entry);
		}
	}
	entry = calloc(1, sizeof(*entry));
	entry->target.data = surface->Data;
	entry->target.width = width;
	entry->target.height = height;
	entry->target.depth = depth;
	entry->target.scale[0] = scale[0];
	entry->target.scale[1] = scale[1];
	entry->screen = screen_sized;
	entry->target.gl_width = (unsigned long)(width * scale[0] + 0.5f);
	entry->target.gl_height = (unsigned long)(height * scale[1] + 0.5f);
	glGenTextures(1, &entry->target.texture);
	glBindTexture(GL_TEXTURE_2D, entry->target.texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	if (depth)
		glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, (GLsizei)entry->target.gl_width,
			(GLsizei)entry->target.gl_height, 0, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, NULL);
	else
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)entry->target.gl_width, (GLsizei)entry->target.gl_height,
			0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
	xgpu_gl_state_invalidate();
	entry->next = render_targets;
	render_targets = entry;
	entry->next_in_bucket = *render_target_bucket(entry->target.data);
	*render_target_bucket(entry->target.data) = entry;
	return entry;
}

#ifdef HALO_ANDROID
static void msaa_resolve(struct render_target_entry *entry);
#endif

struct xgpu_render_target *xgpu_render_target_find(unsigned long data)
{
	struct render_target_entry *entry, *best = NULL;

	for (entry = *render_target_bucket(data); entry; entry = entry->next_in_bucket)
	{
		if (entry->target.data == data && !entry->target.depth && (!best || entry->last_rendered > best->last_rendered))
			best = entry;
	}
#ifdef HALO_ANDROID
	/* read: what the menu's MSAA drew, into the texture */
	msaa_resolve(best);
#endif
	return best ? &best->target : NULL;
}

#ifdef HALO_ANDROID
/* ---------- the in-game menu's anti-aliasing

MSAA with multisampled renderbuffers (OpenGL ES 3.0): while it is on, what
is drawn into the screen's targets (render_target_entry.screen) is drawn
into a renderbuffer of 2 or 4 samples each, the color's and the depth's,
which keep their samples from one framebuffer to the next. Halo draws its
walls in several passes over the same depth (lightmaps, textures,
specular): the depth has to stay as it is while the game draws into its
other targets in between. (GL_EXT_multisampled_render_to_texture, tried
first, gives that up whenever the framebuffer changes: the walls turned
bright and see-through.) A color target is resolved into its texture
(msaa_resolve) when something reads the texture: a draw that samples it
(xgpu_render_target_find), the screenshot, Present. 0 samples where the
GPU has none, or once a renderbuffer or framebuffer could not be made. */
static GLint msaa_maximum;
static BOOL msaa_failed;

static void msaa_initialize(void)
{
	msaa_maximum = 0;
	glGetIntegerv(GL_MAX_SAMPLES, &msaa_maximum);
	platform_log("MSAA: %s (the GPU's most %d samples)", msaa_maximum >= 2 ? "available" :
		"not available", (int)msaa_maximum);
	host_settings_msaa_limit(msaa_maximum >= 4 ? 4 : msaa_maximum >= 2 ? 2 : 0);
}

static void msaa_fail(const char *what)
{
	platform_log("MSAA: %s; anti-aliasing off", what);
	msaa_failed = TRUE;
	host_settings_msaa_limit(0);
}

/* the menu's samples, asked once a frame: 0 (off), 2 or 4 */
static GLsizei msaa_samples(void)
{
	static unsigned long asked_frame;
	static GLsizei samples;
	static BOOL asked;

	if (msaa_failed || msaa_maximum < 2)
		return 0;
	if (!asked || asked_frame != device.frame)
	{
		GLsizei chosen = (GLsizei)host_settings_msaa();

		if (chosen > (GLsizei)msaa_maximum)
			chosen = (GLsizei)msaa_maximum;
		if (chosen < 2)
			chosen = 0;
		if (asked && chosen != samples)
			platform_log("MSAA: %dx from the menu", (int)chosen);
		samples = chosen;
		asked_frame = device.frame;
		asked = TRUE;
	}
	return samples;
}

/* a target's renderbuffer of that many samples (made, or made again when the
number changed); 0 when the GPU would not */
static GLuint msaa_renderbuffer(struct render_target_entry *entry, GLsizei samples)
{
	if (entry->ms_renderbuffer && entry->ms_samples == samples)
		return entry->ms_renderbuffer;
	while (glGetError() != GL_NO_ERROR)
		;
	if (!entry->ms_renderbuffer)
		glGenRenderbuffers(1, &entry->ms_renderbuffer);
	glBindRenderbuffer(GL_RENDERBUFFER, entry->ms_renderbuffer);
	glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, entry->target.depth ? GL_DEPTH24_STENCIL8 : GL_RGBA8,
		(GLsizei)entry->target.gl_width, (GLsizei)entry->target.gl_height);
	glBindRenderbuffer(GL_RENDERBUFFER, 0);
	if (glGetError() != GL_NO_ERROR)
	{
		msaa_fail("no multisampled renderbuffer");
		return 0;
	}
	entry->ms_samples = samples;
	entry->ms_dirty = FALSE;
	return entry->ms_renderbuffer;
}
#else
static GLsizei msaa_samples(void)
{
	return 0;
}
#endif

static GLuint framebuffer_get_samples(GLuint color, GLuint depth, GLsizei samples)
{
	struct framebuffer_entry *entry, **link;
	GLenum draw_buffer = color ? GL_COLOR_ATTACHMENT0 : GL_NONE;

	/* (found, it moves to the front: each draw asks again for the one
	the draw before it did) */
	for (link = &framebuffers; (entry = *link) != NULL; link = &entry->next)
	{
		if (entry->color == color && entry->depth == depth && entry->samples == samples)
		{
			*link = entry->next;
			entry->next = framebuffers;
			framebuffers = entry;
			return entry->framebuffer;
		}
	}
	entry = calloc(1, sizeof(*entry));
	entry->color = color;
	entry->depth = depth;
	entry->samples = samples;
	glGenFramebuffers(1, &entry->framebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, entry->framebuffer);
	if (samples)
	{
		/* (the names are the renderbuffers': msaa_framebuffer) */
		if (color)
			glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
		if (depth)
			glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
	}
	else
	{
		if (color)
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
		if (depth)
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
	}
	glDrawBuffers(1, &draw_buffer);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
	{
		platform_log("framebuffer %u/%u (%d samples) is incomplete", color, depth, (int)samples);
#ifdef HALO_ANDROID
		if (samples)
			msaa_fail("an incomplete multisampled framebuffer");
#endif
	}
	xgpu_gl_state_invalidate();
	entry->next = framebuffers;
	framebuffers = entry;
	return entry->framebuffer;
}

static GLuint framebuffer_get(GLuint color, GLuint depth);

#ifdef HALO_ANDROID
/* the multisampled framebuffer of these targets; 0 when there is none */
static GLuint msaa_framebuffer(struct render_target_entry *color, struct render_target_entry *depth, GLsizei samples)
{
	GLuint color_buffer = color ? msaa_renderbuffer(color, samples) : 0;
	GLuint depth_buffer = depth ? msaa_renderbuffer(depth, samples) : 0;
	GLuint framebuffer;

	if (msaa_failed || (color && !color_buffer) || (depth && !depth_buffer))
		return 0;
	framebuffer = framebuffer_get_samples(color_buffer, depth_buffer, samples);
	return msaa_failed ? 0 : framebuffer;
}

/* the samples drawn since into the target's texture; the framebuffer and
the scissor test as they were, for the draw being prepared */
static void msaa_resolve(struct render_target_entry *entry)
{
	GLuint bound = gl_state.framebuffer, read, draw;
	GLint scissor = 0;

	if (!entry || !entry->ms_dirty || entry->target.depth)
		return;
	entry->ms_dirty = FALSE;
	read = msaa_framebuffer(entry, NULL, entry->ms_samples);
	draw = framebuffer_get(entry->target.texture, 0);
	if (!read)
		return;
	glGetIntegerv(GL_SCISSOR_TEST, &scissor);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
	glDisable(GL_SCISSOR_TEST);
	glBlitFramebuffer(0, 0, (GLint)entry->target.gl_width, (GLint)entry->target.gl_height,
		0, 0, (GLint)entry->target.gl_width, (GLint)entry->target.gl_height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	if (scissor)
		glEnable(GL_SCISSOR_TEST);
	/* (unknown in the cache, the binding is the draw's to make again) */
	glBindFramebuffer(GL_FRAMEBUFFER, bound != (GLuint)~0u ? bound : 0);
}
#endif

static GLuint framebuffer_get(GLuint color, GLuint depth)
{
	return framebuffer_get_samples(color, depth, 0);
}

/* the pixels per unit of the bound targets (render_target_get) */
static float target_scale[2] = { 1.0f, 1.0f };

/* the pixel edge of a coordinate in the bound targets' units: floorf's,
without its call (on 32-bit x86 it saves and restores the FPU's rounding,
several times a draw) */
static GLint target_pixel(float coordinate, int axis)
{
	float value = coordinate * target_scale[axis] + 0.5f;
	GLint pixel = (GLint)value;

	/* (the conversion is toward zero: a negative value with a fraction
	rounds down one more) */
	if ((float)pixel > value)
		pixel--;
	return pixel;
}

/* binds the framebuffer for the current targets; returns FALSE if there is
nothing to draw into */
static BOOL bind_targets(BOOL *has_depth)
{
	struct render_target_entry *color = render_target_get(device.render_target);
	struct render_target_entry *depth = render_target_get(device.depth_stencil);

	if (depth && !depth->target.depth)
		depth = NULL;
	if (!color && !depth)
		return FALSE;
	if (color)
		color->last_rendered = device.frame + 1;
	/* viewports and clears are in the targets' units (render_target_get) */
	target_scale[0] = color ? color->target.scale[0] : depth->target.scale[0];
	target_scale[1] = color ? color->target.scale[1] : depth->target.scale[1];
	/* the screen's targets with the menu's MSAA, when all that is bound
	is the screen's */
	{
		GLsizei samples = msaa_samples();
		GLuint framebuffer = 0;

		if (samples && ((color && !color->screen) || (depth && !depth->screen)))
			samples = 0;
#ifdef HALO_ANDROID
		if (samples)
			framebuffer = msaa_framebuffer(color, depth, samples);
		if (framebuffer)
		{
			if (color)
				color->ms_dirty = TRUE;
		}
		else
		{
			/* (MSAA just turned off: what it drew into the texture first) */
			msaa_resolve(color);
			framebuffer = framebuffer_get(color ? color->target.texture : 0, depth ? depth->target.texture : 0);
		}
#else
		framebuffer = framebuffer_get(color ? color->target.texture : 0, depth ? depth->target.texture : 0);
#endif
		state_framebuffer(framebuffer);
	}
	*has_depth = depth != NULL;
	return TRUE;
}

/* ---------- device creation */

static void gl_initialize(void)
{
	GLint major = 0, minor = 0;
	int index;

	glGetIntegerv(GL_MAJOR_VERSION, &major);
	glGetIntegerv(GL_MINOR_VERSION, &minor);
#ifdef HALO_ANDROID
	{
		BOOL es32 = major > 3 || (major == 3 && minor >= 2);
		const char *vendor = (const char *)glGetString(GL_VENDOR);
		const char *renderer = (const char *)glGetString(GL_RENDERER);

		vertex_bindings_supported = android_use_vertex_bindings(major, minor, vendor, renderer);
		android_cpu_skeletal_vertices = android_is_nvidia(vendor, renderer);
		if (android_cpu_skeletal_vertices)
			platform_log("NVIDIA skeletal compatibility: original NV2A vertex execution on CPU; GPU passthrough; "
				"other meshes unchanged; lens flare visibility without waiting");
		if (android_is_nvidia(vendor, renderer))
			platform_log("Shield vertex compatibility: classic attribute pointers (OpenGL ES %d.%d); vendor=%s; renderer=%s",
				(int)major, (int)minor, vendor ? vendor : "unknown", renderer ? renderer : "unknown");
		else
			platform_log("Patch50: vertex stream bindings %s (OpenGL ES %d.%d)",
				vertex_bindings_supported ? "enabled" : "disabled; ES 3.0 pointer fallback", (int)major, (int)minor);

		/* clip control is emulated in the vertex shader (nv2a_vsh.c) */
		xgpu_capabilities.copy_image = es32 || host_gl_has_extension("GL_EXT_copy_image") ||
			host_gl_has_extension("GL_OES_copy_image");
		xgpu_capabilities.border_clamp = es32 || host_gl_has_extension("GL_EXT_texture_border_clamp") ||
			host_gl_has_extension("GL_OES_texture_border_clamp");
		xgpu_capabilities.anisotropy = host_gl_has_extension("GL_EXT_texture_filter_anisotropic");
		xgpu_capabilities.astc = host_gl_has_extension("GL_KHR_texture_compression_astc_ldr");
		xgpu_capabilities.base_vertex = es32;
		xgpu_capabilities.shading_language = major > 3 || (major == 3 && minor >= 1) ? "310 es" : "300 es";
		if (major > 3 || (major == 3 && minor >= 1))
		{
			GLint counters = 0;

			glGetIntegerv(GL_MAX_FRAGMENT_ATOMIC_COUNTERS, &counters);
			xgpu_capabilities.atomic_counters = counters > 0;
		}
		xgpu_capabilities.s3tc = host_gl_has_extension("GL_EXT_texture_compression_s3tc") ||
			(host_gl_has_extension("GL_EXT_texture_compression_dxt1") &&
			host_gl_has_extension("GL_ANGLE_texture_compression_dxt3") &&
			host_gl_has_extension("GL_ANGLE_texture_compression_dxt5"));
		platform_log("OpenGL ES %d.%d: copy image %d, border clamp %d, anisotropy %d, S3TC %d, ASTC %d, sample counting %d",
			(int)major, (int)minor, xgpu_capabilities.copy_image, xgpu_capabilities.border_clamp,
			xgpu_capabilities.anisotropy, xgpu_capabilities.s3tc, xgpu_capabilities.astc, xgpu_capabilities.atomic_counters);
		platform_log("Patch42: persistent geometry mirror bypassed; fresh vertex/index streaming");
		msaa_initialize();
	}
#else
	if (config_boolean("debug.gl_debug"))
	{
		glEnable(GL_DEBUG_OUTPUT);
		glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
		glDebugMessageCallback(gl_debug_callback, NULL);
	}
	glClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE);
	glEnable(GL_PROGRAM_POINT_SIZE);
#endif
	glGenVertexArrays(1, &device.vertex_array);
	glBindVertexArray(device.vertex_array);
#ifdef HALO_ANDROID
	{
		int ring;

		glGenBuffers(STREAM_BUFFER_RING, device.stream_buffers);
		glGenBuffers(STREAM_BUFFER_RING, device.index_buffers);
		for (ring = 0; ring < STREAM_BUFFER_RING; ring++)
		{
			glBindBuffer(GL_ARRAY_BUFFER, device.stream_buffers[ring]);
			glBufferData(GL_ARRAY_BUFFER, STREAM_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, device.index_buffers[ring]);
			glBufferData(GL_ELEMENT_ARRAY_BUFFER, INDEX_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
		}
		device.stream_buffer = device.stream_buffers[0];
		device.index_buffer = device.index_buffers[0];
	}
#endif
#ifndef HALO_ANDROID
	glGenBuffers(1, &device.stream_buffer);
	glBindBuffer(GL_ARRAY_BUFFER, device.stream_buffer);
	glBufferData(GL_ARRAY_BUFFER, STREAM_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
	glGenBuffers(1, &device.index_buffer);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, device.index_buffer);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, INDEX_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
#endif
	glGenSamplers(D3DTSS_MAXSTAGES, device.samplers);
	glGenQueries(VISIBILITY_TEST_SLOTS + 1, device.queries);
#ifndef HALO_ANDROID
	glGenBuffers(1, &device.visibility_results_buffer);
	glBindBuffer(GL_QUERY_BUFFER, device.visibility_results_buffer);
	glBufferStorage(GL_QUERY_BUFFER, VISIBILITY_TEST_SLOTS * sizeof(GLuint), NULL,
		GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
	device.visibility_results = glMapBufferRange(GL_QUERY_BUFFER, 0, VISIBILITY_TEST_SLOTS * sizeof(GLuint),
		GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT);
	if (!device.visibility_results)
		platform_log("cannot map the visibility test results; tests wait for the GPU");
#endif
#ifdef HALO_ANDROID
	if (xgpu_capabilities.atomic_counters)
	{
		glGenBuffers(1, &device.visibility_counters);
		glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, device.visibility_counters);
		glBufferData(GL_ATOMIC_COUNTER_BUFFER, VISIBILITY_TEST_SLOTS * sizeof(GLuint), NULL, GL_DYNAMIC_DRAW);
		glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, 0);
	}
	device.deferred_active = VISIBILITY_DEFERRED_TESTS;
	if (xgpu_capabilities.atomic_counters && !android_cpu_skeletal_vertices && !config_boolean("display.lens_flare_wait"))
	{
		int ring;

		glGenBuffers(STREAM_BUFFER_RING, device.deferred_counters);
		for (ring = 0; ring < STREAM_BUFFER_RING; ring++)
		{
			glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, device.deferred_counters[ring]);
			glBufferData(GL_ATOMIC_COUNTER_BUFFER, VISIBILITY_DEFERRED_TESTS * sizeof(GLuint), NULL, GL_DYNAMIC_DRAW);
			glGenQueries(VISIBILITY_DEFERRED_TESTS, device.deferred_queries[ring]);
		}
		glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, 0);
		device.visibility_deferred = TRUE;
	}
	platform_log("lens flares: %s", device.visibility_deferred ?
		"visibility read once the GPU has finished the frame (display.lens_flare_wait true waits as up to 1.1.7)" :
		android_cpu_skeletal_vertices ? "visibility read without waiting (NVIDIA)" :
		xgpu_capabilities.atomic_counters ? "visibility read waiting for the GPU (display.lens_flare_wait)" :
		"visibility read without waiting (OpenGL ES 3.0)");
#endif
	for (index = 0; index < XGPU_VERTEX_ATTRIBUTE_COUNT; index++)
	{
		device.attributes[index][3] = 1.0f;
		glVertexAttrib4fv(index, device.attributes[index]);
	}
	memory_watch_initialize();
	debug_settings.skip_vertex_shaders = config_string("debug.gpu_skip_vertex_shaders");
	debug_settings.dump_shaders = *config_string("debug.gpu_dump_shaders") ?
		config_string("debug.gpu_dump_shaders") : NULL;
	debug_settings.statistics = config_boolean("debug.gpu_stats");
	xgpu_gl_state_invalidate();
	device.gl_ready = TRUE;
}

Direct3D *WINAPI Direct3DCreate8(UINT sdk_version)
{
	(void)sdk_version;
	return (Direct3D *)1;
}

void WINAPI Direct3D_SetPushBufferSize(DWORD push_buffer_size, DWORD segment_count)
{
	(void)push_buffer_size;
	(void)segment_count;
}

/* each vertex constant register's serial is the value constants_serial took
when the register last changed; a program's registers are current up to
the serial it recorded when it last uploaded them. The serials are 64-bit:
the count rises with every register a draw changes (a skinned model changes
up to 132), and 32 bits wrapped within minutes at a high frame rate, after
which every program's next draw found none of its registers changed and
drew with what it last uploaded (another object's node matrices: vertices
flung across the screen for a frame). */
static unsigned long long constant_serials[XGPU_VERTEX_CONSTANT_COUNT];
static unsigned long long constants_serial;
/* the register each of the latest serials changed, so a program that is
only a little behind finds its changed registers without a full scan */
#define CONSTANT_LOG_SIZE 1024
static unsigned char constant_log[CONSTANT_LOG_SIZE];
/* the registers changed since the last upload (to any program): the
smallest and largest, and the serial that upload was current to. A program
current to that serial needs them, and nothing in the log. The serial is
64-bit as the others are (cut to 32, it matched a program left at an old
serial, which then took only the checkpoint's registers). */
static unsigned long long constants_checkpoint_serial;
static unsigned long constants_checkpoint_first = XGPU_VERTEX_CONSTANT_COUNT, constants_checkpoint_last;

static void constants_store(unsigned long first, const void *data, unsigned long count)
{
	const float (*values)[4] = data;
	unsigned long index;

	for (index = 0; index < count; index++)
	{
		if (memcmp(device.constants[first + index], values[index], sizeof(device.constants[0])))
		{
			memcpy(device.constants[first + index], values[index], sizeof(device.constants[0]));
			constant_serials[first + index] = ++constants_serial;
			constant_log[constants_serial % CONSTANT_LOG_SIZE] = (unsigned char)(first + index);
			if (constants_checkpoint_first > first + index)
				constants_checkpoint_first = first + index;
			if (constants_checkpoint_last < first + index)
				constants_checkpoint_last = first + index;
		}
	}
}

static void viewport_update_constants(void)
{
	/* Direct3D's reserved constants c[-38] and c[-37] map clip space to
	the screen; zscale is the depth buffer's range */
	float zscale = 16777215.0f;
	unsigned long width, height;
	BOOL depth;

	if (device.depth_stencil)
	{
		struct xgpu_texture_description description;

		xgpu_texture_describe(device.depth_stencil->Format, device.depth_stencil->Size, &description);
		if (description.format == D3DFMT_D16 || description.format == D3DFMT_LIN_D16 ||
			description.format == D3DFMT_F16 || description.format == D3DFMT_LIN_F16)
		{
			zscale = 65535.0f;
		}
	}
	(void)width; (void)height; (void)depth;
	device.viewport_scale[0] = device.viewport.Width * 0.5f;
	device.viewport_scale[1] = -(float)device.viewport.Height * 0.5f;
	device.viewport_scale[2] = zscale * (device.viewport.MaxZ - device.viewport.MinZ);
	device.viewport_scale[3] = 0.0f;
	device.viewport_offset[0] = device.viewport.X + device.viewport.Width * 0.5f;
	device.viewport_offset[1] = device.viewport.Y + device.viewport.Height * 0.5f;
	device.viewport_offset[2] = zscale * device.viewport.MinZ;
	device.viewport_offset[3] = 0.0f;
	if (!(device.shader_constant_mode & D3DSCM_NORESERVEDCONSTANTS))
	{
		constants_store(XGPU_VERTEX_CONSTANT_BIAS - 38, device.viewport_scale, 1);
		constants_store(XGPU_VERTEX_CONSTANT_BIAS - 37, device.viewport_offset, 1);
	}
}

HRESULT WINAPI Direct3D_CreateDevice(UINT adapter, D3DDEVTYPE device_type, void *unused, DWORD behavior_flags,
	D3DPRESENT_PARAMETERS *presentation_parameters, D3DDevice **returned_device)
{
	unsigned long width, height;
	int index;

	(void)adapter;
	(void)device_type;
	(void)unused;
	(void)behavior_flags;
	if (!device.created)
	{
		memset(&device, 0, sizeof(device));
		if (presentation_parameters)
			device.presentation = *presentation_parameters;
		width = device.presentation.BackBufferWidth ? device.presentation.BackBufferWidth : 640;
		height = device.presentation.BackBufferHeight ? device.presentation.BackBufferHeight : 480;
#ifdef HALO_ANDROID
		d3d8_surface_initialize(&device.back_buffer, D3DFMT_LIN_A8R8G8B8, width, height);
		d3d8_surface_initialize(&device.depth_buffer, D3DFMT_LIN_D24S8, width, height);
#else
		/* room for the widest screen, which F11 can switch to (the screen's
		width, above) */
		d3d8_surface_initialize(&device.back_buffer, D3DFMT_LIN_A8R8G8B8, SCREEN_MAXIMUM_WIDTH, height);
		d3d8_surface_initialize(&device.depth_buffer, D3DFMT_LIN_D24S8, SCREEN_MAXIMUM_WIDTH, height);
		d3d8_surface_resize(&device.back_buffer, D3DFMT_LIN_A8R8G8B8, width, height);
		d3d8_surface_resize(&device.depth_buffer, D3DFMT_LIN_D24S8, width, height);
#endif
		device.render_target = &device.back_buffer;
		device.depth_stencil = &device.depth_buffer;
		for (index = 0; index < D3DTS_MAX; index++)
		{
			device.transforms[index]._11 = 1.0f;
			device.transforms[index]._22 = 1.0f;
			device.transforms[index]._33 = 1.0f;
			device.transforms[index]._44 = 1.0f;
		}
		device.viewport.Width = width;
		device.viewport.Height = height;
		device.viewport.MaxZ = 1.0f;
		device.next_vertex_shader_id = 1;
		D3D__RenderState[D3DRS_ZENABLE] = TRUE;
		D3D__RenderState[D3DRS_ZWRITEENABLE] = TRUE;
		D3D__RenderState[D3DRS_ZFUNC] = D3DCMP_LESSEQUAL;
		D3D__RenderState[D3DRS_COLORWRITEENABLE] = D3DCOLORWRITEENABLE_ALL;
		D3D__RenderState[D3DRS_SRCBLEND] = D3DBLEND_ONE;
		D3D__RenderState[D3DRS_DESTBLEND] = D3DBLEND_ZERO;
		D3D__RenderState[D3DRS_BLENDOP] = D3DBLENDOP_ADD;
		D3D__RenderState[D3DRS_CULLMODE] = D3DCULL_CCW;
		D3D__RenderState[D3DRS_FRONTFACE] = D3DFRONT_CW;
		D3D__RenderState[D3DRS_FILLMODE] = D3DFILL_SOLID;
		D3D__RenderState[D3DRS_ALPHAFUNC] = D3DCMP_ALWAYS;
		D3D__RenderState[D3DRS_STENCILFUNC] = D3DCMP_ALWAYS;
		D3D__RenderState[D3DRS_STENCILMASK] = 0xff;
		D3D__RenderState[D3DRS_STENCILWRITEMASK] = 0xff;
		D3D__RenderState[D3DRS_STENCILFAIL] = D3DSTENCILOP_KEEP;
		D3D__RenderState[D3DRS_STENCILZFAIL] = D3DSTENCILOP_KEEP;
		D3D__RenderState[D3DRS_STENCILPASS] = D3DSTENCILOP_KEEP;
		for (index = 0; index < D3DTSS_MAXSTAGES; index++)
		{
			D3D__TextureState[index][D3DTSS_ADDRESSU] = D3DTADDRESS_WRAP;
			D3D__TextureState[index][D3DTSS_ADDRESSV] = D3DTADDRESS_WRAP;
			D3D__TextureState[index][D3DTSS_ADDRESSW] = D3DTADDRESS_WRAP;
			D3D__TextureState[index][D3DTSS_MAGFILTER] = D3DTEXF_POINT;
			D3D__TextureState[index][D3DTSS_MINFILTER] = D3DTEXF_POINT;
			D3D__TextureState[index][D3DTSS_MAXANISOTROPY] = 1;
		}
		viewport_update_constants();

		if (!config_boolean("debug.null_renderer") && platform_video_initialize(width, height))
			gl_initialize();
		else
			platform_log("Direct3D: running without a window (nothing is displayed)");
		device.created = TRUE;
	}
	*returned_device = device_pointer();
	return S_OK;
}

/* ---------- the menus' pointer */

/* a point in the window, as SDL reports it, in the menus' coordinates: the
inverse of the letterboxed display blit at presentation, the screen's
width and the menus' centering (halo_screen_ui_offset) */
static void ui_point_from_window(float window_x, float window_y, short *x, short *y)
{
	struct render_target_entry *back_buffer = render_target_get(&device.back_buffer);
	int window_width, window_height, pixel_width, pixel_height, width, height, left, top;
	float screen_x, screen_y;

	*x = *y = -1;
	if (!back_buffer)
		return;
	platform_video_window_size(&window_width, &window_height);
	platform_video_drawable_size(&pixel_width, &pixel_height);
	if (window_width <= 0 || window_height <= 0)
		return;
#ifdef HALO_ANDROID
	/* the picture fills the whole surface on Android (Present), with no bars */
	width = pixel_width;
	height = pixel_height;
	left = top = 0;
#else
	width = pixel_width;
	height = (int)((long)pixel_width * back_buffer->target.gl_height / back_buffer->target.gl_width);
	if (height > pixel_height)
	{
		height = pixel_height;
		width = (int)((long)pixel_height * back_buffer->target.gl_width / back_buffer->target.gl_height);
	}
	left = (pixel_width - width) / 2;
	top = (pixel_height - height) / 2;
#endif
	screen_x = (window_x * pixel_width / window_width - left) * (float)back_buffer->target.width / (float)width;
	screen_y = (window_y * pixel_height / window_height - top) * (float)back_buffer->target.height / (float)height;
	*x = (short)floorf(screen_x - (float)(halo_screen_width() - 640) / 2.0f);
	*y = (short)floorf(screen_y);
}

int halo_ui_pointer_update(int menus_active, struct halo_ui_pointer *pointer)
{
	struct platform_ui_pointer state;

	platform_ui_pointer_set_active(menus_active != 0);
	if (!menus_active || !device.gl_ready || !platform_ui_pointer_read(&state))
		return 0;
	memset(pointer, 0, sizeof(*pointer));
	ui_point_from_window(state.x, state.y, &pointer->x, &pointer->y);
	ui_point_from_window(state.click_x, state.click_y, &pointer->click_x, &pointer->click_y);
	pointer->moved = state.moved != FALSE;
	pointer->left_clicks = (unsigned char)(state.left_clicks < 255 ? state.left_clicks : 255);
	pointer->right_clicks = (unsigned char)(state.right_clicks < 255 ? state.right_clicks : 255);
	pointer->wheel_steps = (signed char)(state.wheel_steps < -8 ? -8 : state.wheel_steps > 8 ? 8 : state.wheel_steps);
	return 1;
}

/* takes up the display's shape and resolution, or the window's, if they
have changed; between frames, since the game's layout and the targets must
agree for a whole frame. Returns the width the game draws. */
long halo_screen_commit(void)
{
	long width;
	float scale[2];

	if (!screen_width)
		return halo_screen_width();
	screen_mode_choose(&width, scale);
	if (width != screen_width || scale[0] != screen_scale[0] || scale[1] != screen_scale[1])
	{
		platform_log("screen: %ldx%d drawn at %.0fx%.0f", width, SCREEN_HEIGHT,
			width * scale[0], SCREEN_HEIGHT * scale[1]);
#ifdef HALO_ANDROID
		/* the menu's resolution: the screen's targets are made anew at the
		new size as the game next draws into them; those of the size before
		stay (render_target_get), ready for a change back */
		platform_log("screen: the menu's resolution %d (0 native): %.0f lines", host_settings_resolution(),
			SCREEN_HEIGHT * scale[1]);
#endif
		screen_width = width;
		screen_scale[0] = scale[0];
		screen_scale[1] = scale[1];
#ifndef HALO_ANDROID
		if (device.created)
		{
			device.presentation.BackBufferWidth = (UINT)width;
			d3d8_surface_resize(&device.back_buffer, D3DFMT_LIN_A8R8G8B8, (unsigned long)width, SCREEN_HEIGHT);
			d3d8_surface_resize(&device.depth_buffer, D3DFMT_LIN_D24S8, (unsigned long)width, SCREEN_HEIGHT);
		}
#endif
	}
	return screen_width;
}

ULONG WINAPI D3DDevice_Release(void)
{
	return 1;
}

void WINAPI D3DDevice_GetDeviceCaps(D3DCAPS8 *caps)
{
	memset(caps, 0, sizeof(*caps));
	caps->DeviceType = D3DDEVTYPE_HAL;
	caps->MaxTextureWidth = 4096;
	caps->MaxTextureHeight = 4096;
	caps->MaxVolumeExtent = 512;
	caps->MaxTextureRepeat = 8192;
	caps->MaxTextureAspectRatio = 4096;
	caps->MaxAnisotropy = 4;
	caps->MaxTextureBlendStages = 4;
	caps->MaxSimultaneousTextures = 4;
	caps->MaxActiveLights = 8;
	caps->MaxVertexBlendMatrices = 4;
	caps->MaxPointSize = 64.0f;
	caps->MaxPrimitiveCount = 0xfffff;
	caps->MaxVertexIndex = 0xffff;
	caps->MaxStreams = 16;
	caps->MaxStreamStride = 255;
	caps->VertexShaderVersion = D3DVS_VERSION(1, 1);
	caps->MaxVertexShaderConst = 192;
	caps->PixelShaderVersion = D3DPS_VERSION(1, 1);
	caps->MaxPixelShaderValue = 1.0f;
}

void WINAPI D3DDevice_GetBackBuffer(INT back_buffer, D3DBACKBUFFER_TYPE type, D3DSurface **result)
{
	(void)back_buffer;
	(void)type;
	/* like Direct3D, the caller gets a reference it must release */
	device.back_buffer.Common++;
	*result = &device.back_buffer;
}

HRESULT WINAPI D3DDevice_GetDepthStencilSurface(D3DSurface **result)
{
	*result = device.depth_stencil;
	if (!*result)
		return D3DERR_NOTFOUND;
	(*result)->Common++;
	return S_OK;
}

static BOOL trace_frame(void);

void WINAPI D3DDevice_SetRenderTarget(D3DSurface *render_target, D3DSurface *depth_stencil)
{
	if (trace_frame())
		platform_log("set render target %08lx depth %08lx", render_target ? (unsigned long)render_target->Data : 0,
			depth_stencil ? (unsigned long)depth_stencil->Data : 0);
	stats.target_changes++;
	if (render_target)
		device.render_target = render_target;
	device.depth_stencil = depth_stencil;
	/* like Direct3D, reset the viewport to the whole new target */
	if (device.render_target)
	{
		unsigned long width, height;
		BOOL depth;

		surface_dimensions(device.render_target, &width, &height, &depth);
		device.viewport.X = 0;
		device.viewport.Y = 0;
		device.viewport.Width = width;
		device.viewport.Height = height;
		device.viewport.MinZ = 0.0f;
		device.viewport.MaxZ = 1.0f;
	}
	viewport_update_constants();
}

void WINAPI D3DDevice_SetViewport(CONST D3DVIEWPORT8 *viewport)
{
	device.viewport = *viewport;
	viewport_update_constants();
}

void WINAPI D3DDevice_SetTransform(D3DTRANSFORMSTATETYPE state, CONST D3DMATRIX *matrix)
{
	if ((unsigned long)state < D3DTS_MAX)
		device.transforms[state] = *matrix;
}

void WINAPI D3DDevice_GetTransform(D3DTRANSFORMSTATETYPE state, D3DMATRIX *matrix)
{
	if ((unsigned long)state < D3DTS_MAX)
		*matrix = device.transforms[state];
}

void WINAPI D3DDevice_SetFlickerFilter(DWORD filter) { (void)filter; }
void WINAPI D3DDevice_SetSoftDisplayFilter(BOOL enable) { (void)enable; }

void WINAPI D3DDevice_SetShaderConstantMode(D3DSHADERCONSTANTMODE mode)
{
	device.shader_constant_mode = mode;
	viewport_update_constants();
}

/* ---------- GPU synchronisation: GL keeps its own ordering */

BOOL WINAPI D3DDevice_IsBusy(void)
{
	return FALSE;
}

void WINAPI D3DDevice_KickPushBuffer(void)
{
	if (device.gl_ready)
		glFlush();
#ifdef HALO_ANDROID
	frame_profile.flushes++;
#endif
}

void WINAPI D3DDevice_InsertCallback(D3DCALLBACKTYPE type, D3DCALLBACK callback, DWORD context)
{
	(void)type;
	/* the "GPU" reaches the callback immediately */
	if (callback)
		callback(context);
}

/* ---------- visibility (occlusion) tests */

void WINAPI D3DDevice_BeginVisibilityTest(void)
{
	if (!device.gl_ready || device.visibility_test_active)
		return;
	/* the query object is chosen when the test ends; use a scratch one */
	device.visibility_test_active = TRUE;
#ifdef HALO_ANDROID
	visibility_frame_tests++;
	if (device.visibility_deferred)
	{
		unsigned long ring = device.buffer_ring, test = device.deferred_count[ring];
		const GLuint zero = 0;

		device.counter_test = FALSE;
		if (test >= VISIBILITY_DEFERRED_TESTS)
			return; /* (its result slot keeps what it had) */
		device.deferred_active = test;
		device.deferred_count[ring] = test + 1;
		device.deferred_slot[ring][test] = VISIBILITY_TEST_SLOTS; /* (until it ends) */
		device.counter_test = TRUE;
		/* the GPU is done with this frame slot's buffer (present) */
		glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, device.deferred_counters[ring]);
		host_gl_buffer_write(GL_ATOMIC_COUNTER_BUFFER, (unsigned int)(test * sizeof(GLuint)), sizeof(zero), &zero);
		glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, 0);
		glBeginQuery(VISIBILITY_QUERY, device.deferred_queries[ring][test]);
		return;
	}
#endif
	/* Keep a hardware visibility query even when the fragment shader also
	counts samples. ES 3.1 support alone does not verify shader-counter
	readback on the current driver. The Vita uses hardware visibility tests. */
	glBeginQuery(VISIBILITY_QUERY, device.queries[VISIBILITY_TEST_SLOTS]);
#ifdef HALO_ANDROID
	/* counting the samples is only of use to a reader that waits for them */
	device.counter_test = xgpu_capabilities.atomic_counters && android_visibility_wait();
	if (device.counter_test)
	{
		const GLuint zero = 0;

		device.counter_next = (device.counter_next + 1) % VISIBILITY_TEST_SLOTS;
		device.counter_active = device.counter_next;
		glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, device.visibility_counters);
		host_gl_buffer_write(GL_ATOMIC_COUNTER_BUFFER, (unsigned int)(device.counter_active * sizeof(GLuint)),
			sizeof(zero), &zero);
		glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, 0);
		return;
	}
#endif
}

HRESULT WINAPI D3DDevice_EndVisibilityTest(DWORD index)
{
	GLuint scratch;

	if (!device.gl_ready || !device.visibility_test_active)
		return S_OK;
	device.visibility_test_active = FALSE;
	index %= VISIBILITY_TEST_SLOTS;
#ifdef HALO_ANDROID
	if (device.visibility_deferred)
	{
		unsigned long ring = device.buffer_ring, test = device.deferred_active;

		device.counter_test = FALSE;
		if (test >= VISIBILITY_DEFERRED_TESTS)
			return S_OK;
		device.deferred_active = VISIBILITY_DEFERRED_TESTS;
		glEndQuery(VISIBILITY_QUERY);
		device.deferred_slot[ring][test] = index;
		device.deferred_area[ring][test] = target_scale[0] * target_scale[1];
		device.query_pending[index] = TRUE;
		return S_OK;
	}
#endif
	glEndQuery(VISIBILITY_QUERY);
#ifdef HALO_ANDROID
	if (xgpu_capabilities.atomic_counters)
	{
		/* (no counter: a test begun while NVIDIA did not wait) */
		device.counter_of_slot[index] = device.counter_test ? device.counter_active : VISIBILITY_TEST_SLOTS;
	}
#endif
	/* the target's pixels to a game pixel: the result is a count of the
	game's pixels (visibility_unscaled), which the game divides by its own
	test's area (lens flares, rasterizer_lights.c), a split-screen window's
	or the screen's alike */
	device.query_area[index] = target_scale[0] * target_scale[1];
	/* swap the scratch query into the requested slot */
	scratch = device.queries[VISIBILITY_TEST_SLOTS];
	device.queries[VISIBILITY_TEST_SLOTS] = device.queries[index];
	device.queries[index] = scratch;
	device.query_pending[index] = TRUE;
	device.visibility_unread[index] = TRUE;
#ifndef HALO_ANDROID
	if (device.visibility_results)
	{
		/* the GPU writes the count into the slot once it is known (given
		by name: Mesa's GL thread waits for everything before a
		glGetQueryObjectuiv, even one into a bound buffer) */
		glGetQueryBufferObjectuiv(device.queries[index], device.visibility_results_buffer, GL_QUERY_RESULT,
			(GLintptr)(index * sizeof(GLuint)));
	}
#endif
	return S_OK;
}

/* a count of pixels in the game's pixels (Android too: its sample counter
counts the target's pixels, at 1080p some five for a game pixel, so a lens
flare whose test a pillar covered all but a fifth shone in full through it;
device report of 22.11.2026) */
static GLuint visibility_unscaled(GLuint samples, DWORD index)
{
	float area = device.query_area[index];

	return area > 1.0f ? (GLuint)(samples / area + 0.5f) : samples;
}

#ifdef HALO_ANDROID
/* the tests of the frame that last used stream ring slot `ring`, which the
GPU has finished (present waited for it): each result slot takes its latest,
counted as the waiting read below counts it */
static void visibility_deferred_read(unsigned long ring)
{
	static GLuint counts[VISIBILITY_DEFERRED_TESTS];
	unsigned long test, tests = device.deferred_count[ring];
	double start;

	if (!tests)
		return;
	start = hitch_now();
	host_gl_read_buffer_words(device.deferred_counters[ring], 0, (unsigned int)tests, counts);
	for (test = 0; test < tests; test++)
	{
		DWORD index = device.deferred_slot[ring][test];
		float area = device.deferred_area[ring][test];
		GLuint hardware_visible = 0, samples = counts[test];

		if (index >= VISIBILITY_TEST_SLOTS)
			continue;
		glGetQueryObjectuiv(device.deferred_queries[ring][test], GL_QUERY_RESULT, &hardware_visible);
		if (!hardware_visible)
			samples = 0;
		else if (!samples)
			samples = VISIBILITY_ALL_SAMPLES;
		else
		{
			samples = area > 1.0f ? (GLuint)(samples / area + 0.5f) : samples;
			if (!samples)
				samples = 1;
		}
		device.visibility_known[index] = samples;
	}
	device.deferred_count[ring] = 0;
	visibility_frame_ms += hitch_now() - start;
}
#endif

HRESULT WINAPI D3DDevice_GetVisibilityTestResult(DWORD index, UINT *result, ULONGLONG *time_stamp)
{
	GLuint available = 0, samples = 0;

	if (time_stamp)
		*time_stamp = 0;
	index %= VISIBILITY_TEST_SLOTS;
	if (!device.gl_ready || !device.query_pending[index])
	{
		if (result)
			*result = 0;
		return S_OK;
	}
#ifdef HALO_ANDROID
	if (device.visibility_deferred)
	{
		/* the latest test of this slot the GPU has finished (present) */
		if (result)
			*result = device.visibility_known[index];
		return S_OK;
	}
	/* NVIDIA: the latest finished hardware result below, as on ES 3.0, so
	the CPU never waits for the whole previous frame on the GPU at the start
	of every frame */
	if (xgpu_capabilities.atomic_counters && android_visibility_wait())
	{
		GLuint hardware_visible = 0;
		double start = hitch_now();

		/* reading the buffer waits for the draws that counted */
		if (device.counter_of_slot[index] < VISIBILITY_TEST_SLOTS)
			samples = host_gl_read_buffer_word(device.visibility_counters,
				(unsigned int)(device.counter_of_slot[index] * sizeof(GLuint)));
		glGetQueryObjectuiv(device.queries[index], GL_QUERY_RESULT, &hardware_visible);
		/* A hardware query still detects visible geometry if an atomic
		counter was not written or could not be mapped. Preserve the exact
		count for partial occlusion when both paths agree. */
		if (!hardware_visible)
			samples = 0;
		else if (!samples)
			samples = VISIBILITY_ALL_SAMPLES;
		else
		{
			samples = visibility_unscaled(samples, index);
			/* a pixel or two that a scaled count rounds away stay visible */
			if (!samples)
				samples = 1;
		}
		visibility_frame_ms += hitch_now() - start;
		if (result)
			*result = samples;
		return S_OK;
	}
#endif
#ifndef HALO_ANDROID
	if (device.visibility_results)
	{
		/* the latest count the GPU has written: from this test, or while
		the GPU is still behind, from the slot's earlier ones */
		if (result)
			*result = visibility_unscaled(device.visibility_results[index], index);
		return S_OK;
	}
#endif
	if (device.visibility_unread[index])
	{
		glGetQueryObjectuiv(device.queries[index], GL_QUERY_RESULT_AVAILABLE, &available);
		if (available)
		{
			glGetQueryObjectuiv(device.queries[index], GL_QUERY_RESULT, &samples);
#ifdef HALO_ANDROID
			/* ES reports any passing sample; the game expects a pixel count. */
			if (samples)
				samples = VISIBILITY_ALL_SAMPLES;
#else
			samples = visibility_unscaled(samples, index);
#endif
			device.visibility_known[index] = samples;
			device.visibility_unread[index] = FALSE;
		}
	}
	if (result)
		*result = device.visibility_known[index];
	return S_OK;
}

/* ---------- render and texture stage state */

void D3DFASTCALL D3DDevice_SetRenderState_Simple(DWORD method, DWORD value)
{
	/* callers also store the value in D3D__RenderState themselves */
	(void)method;
	(void)value;
}

void D3DFASTCALL D3DDevice_SetRenderState_Deferred(D3DRENDERSTATETYPE state, DWORD value)
{
	if ((unsigned long)state < D3DRS_MAX)
		D3D__RenderState[state] = value;
}

void WINAPI D3DDevice_SetRenderState_ZBias(DWORD value);

void WINAPI D3DDevice_SetRenderStateNotInline(D3DRENDERSTATETYPE state, DWORD value)
{
	if (state == D3DRS_ZBIAS)
		D3DDevice_SetRenderState_ZBias(value);
	else if ((unsigned long)state < D3DRS_MAX)
		D3D__RenderState[state] = value;
}

/* As the Xbox's D3D8 does it: a z bias is a polygon offset of -bias depth
units plus -bias/4 times the polygon's depth slope, enabled for every fill
mode. Without the slope term, decals (biased by 8) fight with the surface
under them wherever it is seen at an angle. */
void WINAPI D3DDevice_SetRenderState_ZBias(DWORD value)
{
	float offset = -(float)value;
	float slope = offset * 0.25f;
	DWORD enable = value != 0;

	memcpy(&D3D__RenderState[D3DRS_POLYGONOFFSETZSLOPESCALE], &slope, sizeof(slope));
	memcpy(&D3D__RenderState[D3DRS_POLYGONOFFSETZOFFSET], &offset, sizeof(offset));
	D3D__RenderState[D3DRS_POINTOFFSETENABLE] = enable;
	D3D__RenderState[D3DRS_WIREFRAMEOFFSETENABLE] = enable;
	D3D__RenderState[D3DRS_SOLIDOFFSETENABLE] = enable;
	D3D__RenderState[D3DRS_ZBIAS] = value;
}

#define COMPLEX_RENDER_STATE(name, state) \
	void WINAPI D3DDevice_SetRenderState_##name(DWORD value) { D3D__RenderState[state] = value; }

COMPLEX_RENDER_STATE(PSTextureModes, D3DRS_PSTEXTUREMODES)
COMPLEX_RENDER_STATE(VertexBlend, D3DRS_VERTEXBLEND)
COMPLEX_RENDER_STATE(FogColor, D3DRS_FOGCOLOR)
COMPLEX_RENDER_STATE(FillMode, D3DRS_FILLMODE)
COMPLEX_RENDER_STATE(BackFillMode, D3DRS_BACKFILLMODE)
COMPLEX_RENDER_STATE(TwoSidedLighting, D3DRS_TWOSIDEDLIGHTING)
COMPLEX_RENDER_STATE(NormalizeNormals, D3DRS_NORMALIZENORMALS)
COMPLEX_RENDER_STATE(ZEnable, D3DRS_ZENABLE)
COMPLEX_RENDER_STATE(StencilEnable, D3DRS_STENCILENABLE)
COMPLEX_RENDER_STATE(StencilFail, D3DRS_STENCILFAIL)
COMPLEX_RENDER_STATE(FrontFace, D3DRS_FRONTFACE)
COMPLEX_RENDER_STATE(CullMode, D3DRS_CULLMODE)
COMPLEX_RENDER_STATE(TextureFactor, D3DRS_TEXTUREFACTOR)
COMPLEX_RENDER_STATE(LogicOp, D3DRS_LOGICOP)
COMPLEX_RENDER_STATE(EdgeAntiAlias, D3DRS_EDGEANTIALIAS)
COMPLEX_RENDER_STATE(MultiSampleAntiAlias, D3DRS_MULTISAMPLEANTIALIAS)
COMPLEX_RENDER_STATE(MultiSampleMask, D3DRS_MULTISAMPLEMASK)
COMPLEX_RENDER_STATE(MultiSampleType, D3DRS_MULTISAMPLETYPE)
COMPLEX_RENDER_STATE(ShadowFunc, D3DRS_SHADOWFUNC)
COMPLEX_RENDER_STATE(LineWidth, D3DRS_LINEWIDTH)
COMPLEX_RENDER_STATE(Dxt1NoiseEnable, D3DRS_DXT1NOISEENABLE)
COMPLEX_RENDER_STATE(YuvEnable, D3DRS_YUVENABLE)
COMPLEX_RENDER_STATE(OcclusionCullEnable, D3DRS_OCCLUSIONCULLENABLE)
COMPLEX_RENDER_STATE(StencilCullEnable, D3DRS_STENCILCULLENABLE)
COMPLEX_RENDER_STATE(RopZCmpAlwaysRead, D3DRS_ROPZCMPALWAYSREAD)
COMPLEX_RENDER_STATE(RopZRead, D3DRS_ROPZREAD)
COMPLEX_RENDER_STATE(DoNotCullUncompressed, D3DRS_DONOTCULLUNCOMPRESSED)

void D3DFASTCALL D3DDevice_SetTextureState_Deferred(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD value)
{
	if (stage < D3DTSS_MAXSTAGES && (unsigned long)type < D3DTSS_MAX)
		D3D__TextureState[stage][type] = value;
}

void WINAPI D3DDevice_SetTextureState_TexCoordIndex(DWORD stage, DWORD value)
{
	if (stage < D3DTSS_MAXSTAGES)
		D3D__TextureState[stage][D3DTSS_TEXCOORDINDEX] = value;
}

void WINAPI D3DDevice_SetTextureState_BorderColor(DWORD stage, DWORD value)
{
	if (stage < D3DTSS_MAXSTAGES)
		D3D__TextureState[stage][D3DTSS_BORDERCOLOR] = value;
}

void WINAPI D3DDevice_SetTextureState_ColorKeyColor(DWORD stage, DWORD value)
{
	if (stage < D3DTSS_MAXSTAGES)
		D3D__TextureState[stage][D3DTSS_COLORKEYCOLOR] = value;
}

void WINAPI D3DDevice_SetTextureState_BumpEnv(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD value)
{
	if (stage < D3DTSS_MAXSTAGES && (unsigned long)type < D3DTSS_MAX)
		D3D__TextureState[stage][type] = value;
}

void WINAPI D3DDevice_SetTexture(DWORD stage, D3DBaseTexture *texture)
{
	if (stage < D3DTSS_MAXSTAGES)
		device.textures[stage] = texture;
}

void WINAPI D3DDevice_SetPalette(DWORD stage, D3DPalette *palette)
{
	if (stage < D3DTSS_MAXSTAGES)
		device.palettes[stage] = palette;
}

void WINAPI D3DDevice_SetPixelShaderProgram(D3DPIXELSHADERDEF *definition)
{
	/* the definition's members are the pixel shader render states */
	if (!definition)
		return;
	memcpy(&D3D__RenderState[D3DRS_PSALPHAINPUTS0], definition->PSAlphaInputs, sizeof(definition->PSAlphaInputs));
	D3D__RenderState[D3DRS_PSFINALCOMBINERINPUTSABCD] = definition->PSFinalCombinerInputsABCD;
	D3D__RenderState[D3DRS_PSFINALCOMBINERINPUTSEFG] = definition->PSFinalCombinerInputsEFG;
	memcpy(&D3D__RenderState[D3DRS_PSCONSTANT0_0], definition->PSConstant0, sizeof(definition->PSConstant0));
	memcpy(&D3D__RenderState[D3DRS_PSCONSTANT1_0], definition->PSConstant1, sizeof(definition->PSConstant1));
	memcpy(&D3D__RenderState[D3DRS_PSALPHAOUTPUTS0], definition->PSAlphaOutputs, sizeof(definition->PSAlphaOutputs));
	memcpy(&D3D__RenderState[D3DRS_PSRGBINPUTS0], definition->PSRGBInputs, sizeof(definition->PSRGBInputs));
	D3D__RenderState[D3DRS_PSCOMPAREMODE] = definition->PSCompareMode;
	D3D__RenderState[D3DRS_PSFINALCOMBINERCONSTANT0] = definition->PSFinalCombinerConstant0;
	D3D__RenderState[D3DRS_PSFINALCOMBINERCONSTANT1] = definition->PSFinalCombinerConstant1;
	memcpy(&D3D__RenderState[D3DRS_PSRGBOUTPUTS0], definition->PSRGBOutputs, sizeof(definition->PSRGBOutputs));
	D3D__RenderState[D3DRS_PSCOMBINERCOUNT] = definition->PSCombinerCount;
	D3D__RenderState[D3DRS_PSTEXTUREMODES] = definition->PSTextureModes;
	D3D__RenderState[D3DRS_PSDOTMAPPING] = definition->PSDotMapping;
	D3D__RenderState[D3DRS_PSINPUTTEXTURE] = definition->PSInputTexture;
}

/* ---------- vertex shaders */

static unsigned long vertex_type_bytes(unsigned long type)
{
	switch (type)
	{
	case D3DVSDT_FLOAT1: return 4;
	case D3DVSDT_FLOAT2: return 8;
	case D3DVSDT_FLOAT3: return 12;
	case D3DVSDT_FLOAT4: return 16;
	case D3DVSDT_D3DCOLOR: return 4;
	case D3DVSDT_SHORT1: return 2;
	case D3DVSDT_SHORT2: return 4;
	case D3DVSDT_SHORT3: return 6;
	case D3DVSDT_SHORT4: return 8;
	case D3DVSDT_NORMSHORT1: return 2;
	case D3DVSDT_NORMSHORT2: return 4;
	case D3DVSDT_NORMSHORT3: return 6;
	case D3DVSDT_NORMSHORT4: return 8;
	case D3DVSDT_NORMPACKED3: return 4;
	case D3DVSDT_PBYTE1: return 1;
	case D3DVSDT_PBYTE2: return 2;
	case D3DVSDT_PBYTE3: return 3;
	case D3DVSDT_PBYTE4: return 4;
	case D3DVSDT_FLOAT2H: return 12;
	default: return 0;
	}
}

static void parse_declaration(struct vertex_shader_object *object, const DWORD *declaration)
{
	unsigned long stream = 0;
	unsigned long offsets[16] = { 0 };

	for (; declaration && *declaration != D3DVSD_END(); declaration++)
	{
		DWORD token = *declaration;
		unsigned long token_type = (token & D3DVSD_TOKENTYPEMASK) >> D3DVSD_TOKENTYPESHIFT;

		switch (token_type)
		{
		case D3DVSD_TOKEN_STREAM:
			stream = token & D3DVSD_STREAMNUMBERMASK;
			break;
		case D3DVSD_TOKEN_STREAMDATA:
			if (token & D3DVSD_DATALOADTYPEMASK)
			{
				/* skip: the count is in dwords, or in bytes with bit 27 */
				unsigned long count = (token & D3DVSD_SKIPCOUNTMASK) >> D3DVSD_SKIPCOUNTSHIFT;

				offsets[stream] += (token & 0x08000000) ? count : count * 4;
			}
			else if (object->element_count < XGPU_VERTEX_ATTRIBUTE_COUNT)
			{
				struct vertex_element *element = &object->elements[object->element_count++];

				element->reg = (unsigned char)(token & D3DVSD_VERTEXREGMASK);
				element->stream = (unsigned char)stream;
				element->type = (unsigned char)((token & D3DVSD_DATATYPEMASK) >> D3DVSD_DATATYPESHIFT);
				element->bytes = (unsigned char)vertex_type_bytes(element->type);
				element->offset = (unsigned short)offsets[stream];
				offsets[stream] += element->bytes;
				if (element->type == D3DVSDT_NORMPACKED3)
					object->packed_mask |= 1UL << element->reg;
			}
			break;
		case D3DVSD_TOKEN_CONSTMEM:
			declaration += ((token & D3DVSD_CONSTCOUNTMASK) >> D3DVSD_CONSTCOUNTSHIFT) * 4;
			break;
		case D3DVSD_TOKEN_EXT:
			declaration += (token & D3DVSD_EXTCOUNTMASK) >> D3DVSD_EXTCOUNTSHIFT;
			break;
		default:
			break;
		}
	}
}

HRESULT WINAPI D3DDevice_CreateVertexShader(CONST DWORD *declaration, CONST DWORD *function, DWORD *handle, DWORD usage)
{
	struct vertex_shader_object *object = calloc(1, sizeof(*object));

	(void)usage;
	if (!object)
		return E_OUTOFMEMORY;
	object->signature = VERTEX_SHADER_SIGNATURE;
	object->id = device.next_vertex_shader_id++;
	if (function)
	{
		/* header: program type in the low word, instruction count in the high */
		object->instruction_count = function[0] >> 16;
		object->instructions = malloc(object->instruction_count * 4 * sizeof(DWORD));
		memcpy(object->instructions, function + 1, object->instruction_count * 4 * sizeof(DWORD));
	}
	parse_declaration(object, declaration);
	/* odd values are FVF codes; programmable shader handles are even */
	*handle = (DWORD)object;
	return S_OK;
}

static struct vertex_shader_object *vertex_shader_from_handle(DWORD handle)
{
	struct vertex_shader_object *object = (struct vertex_shader_object *)handle;

	if (!handle || (handle & 1) || object->signature != VERTEX_SHADER_SIGNATURE)
		return NULL;
	return object;
}

void WINAPI D3DDevice_DeleteVertexShader(DWORD handle)
{
	/* programs stay cached; the object is small */
	(void)handle;
}

void WINAPI D3DDevice_SetVertexShader(DWORD handle)
{
	struct vertex_shader_object *object = vertex_shader_from_handle(handle);

	if (object)
	{
		device.vertex_shader = object;
		device.program_address = 0;
		device.program_slots[0] = object;
	}
}

void WINAPI D3DDevice_LoadVertexShader(DWORD handle, DWORD address)
{
	if (address < VERTEX_PROGRAM_SLOTS)
		device.program_slots[address] = vertex_shader_from_handle(handle);
}

void WINAPI D3DDevice_SelectVertexShader(DWORD handle, DWORD address)
{
	struct vertex_shader_object *object = vertex_shader_from_handle(handle);

	if (object)
		device.vertex_shader = object;
	if (address < VERTEX_PROGRAM_SLOTS)
		device.program_address = address;
}

void WINAPI D3DDevice_GetVertexShaderSize(DWORD handle, UINT *size)
{
	struct vertex_shader_object *object = vertex_shader_from_handle(handle);

	*size = object ? object->instruction_count : 0;
}

void WINAPI D3DDevice_SetVertexShaderConstant(INT reg, CONST void *constant_data, DWORD constant_count)
{
	long first = reg + XGPU_VERTEX_CONSTANT_BIAS;

	if (first < 0 || first >= XGPU_VERTEX_CONSTANT_COUNT)
		return;
	if (first + (long)constant_count > XGPU_VERTEX_CONSTANT_COUNT)
		constant_count = XGPU_VERTEX_CONSTANT_COUNT - first;
	constants_store((unsigned long)first, constant_data, constant_count);
}

/* the program that runs: the one loaded at the selected address, else the
current shader's own */
static struct vertex_shader_object *current_program(void)
{
	struct vertex_shader_object *program = device.program_slots[device.program_address];

	return program ? program : device.vertex_shader;
}

/* ---------- program cache */

/* size is a multiple of 4 */
static unsigned long hash_words(const void *data, unsigned long size)
{
	const DWORD *words = data;
	unsigned long hash = 2166136261UL;

	for (size /= 4; size; size--)
		hash = (hash ^ *words++) * 16777619UL;
	return hash;
}

static GLuint vertex_shader_get(struct vertex_shader_object *program, BOOL immediate)
{
	int variant = immediate ? 1 : 0;

#ifdef HALO_ANDROID
	android_active_cpu_program = NULL;
	if (android_cpu_skeletal_vertices)
	{
		BOOL declaration_supported = TRUE;
		unsigned long index;
		if (!immediate)
			for (index = 0; index < device.vertex_shader->element_count; index++)
			{
				unsigned long type = device.vertex_shader->elements[index].type;
				if (type != D3DVSDT_NONE && !vertex_type_bytes(type)) declaration_supported = FALSE;
			}
		if (!program->cpu_checked)
		{
			program->cpu_program = nv2a_cpu_program_create(program->instructions, program->instruction_count);
			program->cpu_checked = TRUE;
			if (program->cpu_program)
				platform_log("NVIDIA CPU skeletal shader %lu: %lu original instructions, %s", program->id, program->instruction_count,
					nv2a_cpu_program_is_specialized(program->cpu_program) ? "fixed CPU executor v1" : "interpreter fallback");
		}
		if (declaration_supported && program->cpu_program)
		{
			/* All skeletal shaders share one small GPU vertex shader. */
			if (!android_cpu_vertex_shader_attempted)
			{
				char *source = nv2a_cpu_vertex_glsl();
				android_cpu_vertex_shader_attempted = TRUE;
				android_cpu_vertex_shader = shader_shared(GL_VERTEX_SHADER, source, "CPU skeletal passthrough");
				free(source);
				if (!android_cpu_vertex_shader)
					platform_log("NVIDIA CPU skeletal passthrough unavailable; retaining original GPU shaders");
			}
			if (android_cpu_vertex_shader)
			{
				android_active_cpu_program = program->cpu_program;
				return android_cpu_vertex_shader;
			}
		}
	}
#endif

	if (!program->shader[variant])
	{
		char *source = nv2a_vertex_shader_to_glsl(program->instructions, program->instruction_count,
			immediate ? 0 : device.vertex_shader->packed_mask);

		program->shader[variant] = shader_shared(GL_VERTEX_SHADER, source, "vertex");
		if (debug_settings.dump_shaders)
		{
			char path[512];
			FILE *file;

			snprintf(path, sizeof(path), "%s/vs%03lu_%d.glsl", debug_settings.dump_shaders, program->id, variant);
			if ((file = fopen(path, "w")) != NULL)
			{
				fputs(source, file);
				fclose(file);
			}
		}
		free(source);
	}
	return program->shader[variant];
}

typedef char pixel_shader_key_size_assert[sizeof(struct nv2a_pixel_shader_key) % 4 == 0 ? 1 : -1];

static GLuint fragment_shader_get(const struct nv2a_pixel_shader_key *key)
{
	/* consecutive draws mostly use one of a few pixel shaders (an object's
	parts take turns) */
#define RECENT_FRAGMENT_COUNT 4
	static struct fragment_entry *recent[RECENT_FRAGMENT_COUNT];
	static unsigned long recent_next;
	unsigned long hash, index;
	struct fragment_entry **bucket;
	struct fragment_entry *entry;
	char *source;

	for (index = 0; index < RECENT_FRAGMENT_COUNT; index++)
	{
		if (recent[index] && !memcmp(&recent[index]->key, key, sizeof(*key)))
			return recent[index]->shader;
	}
	hash = hash_words(key, sizeof(*key));
	bucket = &fragment_buckets[hash % FRAGMENT_BUCKETS];
	for (entry = *bucket; entry; entry = entry->next)
	{
		if (entry->hash == hash && !memcmp(&entry->key, key, sizeof(*key)))
		{
			recent[recent_next++ % RECENT_FRAGMENT_COUNT] = entry;
			return entry->shader;
		}
	}
	entry = calloc(1, sizeof(*entry));
	entry->hash = hash;
	entry->key = *key;
	source = nv2a_pixel_shader_to_glsl(key);
	entry->shader = shader_shared(GL_FRAGMENT_SHADER, source, "pixel");
	if (debug_settings.dump_shaders)
	{
		char path[512];
		FILE *file;

		snprintf(path, sizeof(path), "%s/ps_%08lx.glsl", debug_settings.dump_shaders, hash);
		if ((file = fopen(path, "w")) != NULL)
		{
			fputs(source, file);
			fclose(file);
		}
	}
	free(source);
	entry->next = *bucket;
	*bucket = entry;
	recent[recent_next++ % RECENT_FRAGMENT_COUNT] = entry;
	return entry->shader;
}

static struct program_entry *program_get(GLuint vertex_shader, GLuint fragment_shader)
{
	static struct program_entry *last;
	unsigned long hash = (vertex_shader * 2654435761UL) ^ fragment_shader;
	struct program_entry **bucket = &program_buckets[hash % PROGRAM_BUCKETS];
	struct program_entry *entry;
	GLint status = 0;
	int stage;

	if (last && last->vertex_shader == vertex_shader && last->fragment_shader == fragment_shader)
		return last;
	for (entry = *bucket; entry; entry = entry->next)
	{
		if (entry->vertex_shader == vertex_shader && entry->fragment_shader == fragment_shader)
		{
			if (!entry->program)
				return NULL;
			last = entry;
			return entry;
		}
	}
	entry = calloc(1, sizeof(*entry));
	entry->vertex_shader = vertex_shader;
	entry->fragment_shader = fragment_shader;
	memset(&entry->uniforms, 0xff, sizeof(entry->uniforms));
	entry->next = *bucket;
	*bucket = entry;
	if (!vertex_shader || !fragment_shader)
		return NULL;

	entry->program = glCreateProgram();
	{
#ifdef HALO_ANDROID
		unsigned long long key = program_cache_key(vertex_shader, fragment_shader);
		double start = hitch_now();

		if (key && program_cache_load(entry->program, key))
		{
			status = 1;
			xgpu_hitch.cached++;
		}
		else
		{
			if (key)
				glProgramParameteri(entry->program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
#endif
			glAttachShader(entry->program, vertex_shader);
			glAttachShader(entry->program, fragment_shader);
			glLinkProgram(entry->program);
			glGetProgramiv(entry->program, GL_LINK_STATUS, &status);
#ifdef HALO_ANDROID
			xgpu_hitch.links++;
			xgpu_hitch.link_ms += hitch_now() - start;
			if (status && key)
				program_cache_save(entry->program, key);
		}
		if (status && key)
			shader_warm_note(program_cache_shader_hashes[vertex_shader], program_cache_shader_hashes[fragment_shader]);
#endif
	}
	if (!status)
	{
		char log[4096];

		glGetProgramInfoLog(entry->program, sizeof(log), NULL, log);
		platform_log("cannot link a shader program: %s", log);
		entry->program = 0;
		return NULL;
	}
	state_program(entry->program);
	entry->constants = glGetUniformLocation(entry->program, "c");
	entry->constant_count = XGPU_VERTEX_CONSTANT_COUNT;
	if (entry->constants >= 0)
	{
		unsigned long index;

		/* c[i] is usually at c's location plus i, and the compiler may
		drop registers past the last one the program reads */
		entry->constants_consecutive = TRUE;
		for (index = 1; index < XGPU_VERTEX_CONSTANT_COUNT; index++)
		{
			char name[16];
			GLint location;

			snprintf(name, sizeof(name), "c[%lu]", index);
			location = glGetUniformLocation(entry->program, name);
			if (location < 0)
			{
				entry->constant_count = index;
				break;
			}
			if (location != entry->constants + (GLint)index)
			{
				entry->constants_consecutive = FALSE;
				entry->constant_count = XGPU_VERTEX_CONSTANT_COUNT;
				break;
			}
		}
	}
	entry->viewport_scale = glGetUniformLocation(entry->program, "viewport_scale");
	entry->viewport_offset = glGetUniformLocation(entry->program, "viewport_offset");
	entry->point_size = glGetUniformLocation(entry->program, "point_size");
	entry->ps_c0 = glGetUniformLocation(entry->program, "ps_c0");
	entry->ps_c1 = glGetUniformLocation(entry->program, "ps_c1");
	entry->ps_final_c0 = glGetUniformLocation(entry->program, "ps_final_c0");
	entry->ps_final_c1 = glGetUniformLocation(entry->program, "ps_final_c1");
	entry->fog_color = glGetUniformLocation(entry->program, "fog_color");
	entry->fog_parameters = glGetUniformLocation(entry->program, "fog_parameters");
	entry->alpha_reference = glGetUniformLocation(entry->program, "alpha_reference");
	entry->bump_matrix = glGetUniformLocation(entry->program, "bump_matrix");
	entry->bump_luminance = glGetUniformLocation(entry->program, "bump_luminance");
	entry->texture_scale = glGetUniformLocation(entry->program, "texture_scale");
	entry->texture_lod_bias = glGetUniformLocation(entry->program, "texture_lod_bias");
	entry->screen_offset = glGetUniformLocation(entry->program, "screen_offset");
	for (stage = 0; stage < D3DTSS_MAXSTAGES; stage++)
	{
		char name[8];

		snprintf(name, sizeof(name), "tex%d", stage);
		glUniform1i(glGetUniformLocation(entry->program, name), stage);
	}
	last = entry;
	return entry;
}

#ifdef HALO_ANDROID
/* a level was loaded (main_new_map): the programs it linked before are made
now, and the ones it links from here on are noted in its list */
void halo_shader_map_loaded(const char *map_name)
{
	char name[128];
	unsigned long long vertex, fragment;
	unsigned long index, ready = 0, missing = 0, loaded, links;
	double start;
	FILE *file;

	shader_warm.list[0] = 0;
	shader_warm.count = 0;
	if (!device.created || !map_name || !*map_name || !shader_warm_ready())
		return;
	for (index = 0; map_name[index] && index + 1 < sizeof(name); index++)
	{
		char c = map_name[index];

		name[index] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-') ? c : '_';
	}
	name[index] = 0;
	snprintf(shader_warm.list, sizeof(shader_warm.list), "%s/levels/%s.txt", program_cache.directory, name);
	if ((file = fopen(shader_warm.list, "r")) == NULL)
	{
		platform_log("shader warm-up: %s has no list yet; the programs it links are noted from now on", map_name);
		return;
	}
	while (shader_warm.count < SHADER_WARM_PAIRS && fscanf(file, "%llx %llx", &vertex, &fragment) == 2)
	{
		if (vertex && fragment && !shader_warm_known(vertex, fragment))
		{
			shader_warm.pairs[shader_warm.count][0] = vertex;
			shader_warm.pairs[shader_warm.count][1] = fragment;
			shader_warm.count++;
		}
	}
	fclose(file);

	start = hitch_now();
	loaded = program_cache.loaded;
	links = xgpu_hitch.links;
	for (index = 0; index < shader_warm.count; index++)
	{
		GLuint vertex_shader = shader_warm_shader(GL_VERTEX_SHADER, shader_warm.pairs[index][0]);
		GLuint fragment_shader = shader_warm_shader(GL_FRAGMENT_SHADER, shader_warm.pairs[index][1]);

		if (vertex_shader && fragment_shader && program_get(vertex_shader, fragment_shader))
			ready++;
		else
			missing++;
	}
	platform_log("shader warm-up: %s: %lu programs ready in %.0f ms (%lu from the shader cache, %lu linked), %lu missing",
		map_name, ready, hitch_now() - start, program_cache.loaded - loaded, xgpu_hitch.links - links, missing);
}
#endif

/* ---------- per-draw state */

static unsigned long stage_texture_mode(int stage)
{
	return (D3D__RenderState[D3DRS_PSTEXTUREMODES] >> (5 * stage)) & 0x1f;
}

static GLenum address_mode(DWORD mode)
{
	switch (mode)
	{
	case D3DTADDRESS_MIRROR: return GL_MIRRORED_REPEAT;
	case D3DTADDRESS_CLAMP: return GL_CLAMP_TO_EDGE;
#ifdef HALO_ANDROID
	case D3DTADDRESS_BORDER: return xgpu_capabilities.border_clamp ? GL_CLAMP_TO_BORDER : GL_CLAMP_TO_EDGE;
#else
	case D3DTADDRESS_BORDER: return GL_CLAMP_TO_BORDER;
#endif
	case D3DTADDRESS_CLAMPTOEDGE: return GL_CLAMP_TO_EDGE;
	default: return GL_REPEAT;
	}
}

/* display.anisotropic_filtering: the most texels along a pixel's footprint
that a texture with mip levels is sampled with where the game filters it
linearly, 0 or 1 for the game's own filtering. The Xbox game asks for none
(it never sets D3DTEXF_ANISOTROPIC or D3DTSS_MAXANISOTROPY), so the floors,
walls and terrain seen at a grazing angle blur toward their smaller mip
levels. At most the GPU's most (16 on the desktop's), and none on GLES
without GL_EXT_texture_filter_anisotropic. Read once; on Android the in-game
menu's choice (Off, 2x, 4x, 8x; host_settings_texture_filter) instead, asked
once a frame: configure_sampler then sets each sampler again. */
static DWORD anisotropic_filtering(void)
{
	static long configured = -1;
	static GLint maximum = 1;
#ifdef HALO_ANDROID
	static unsigned long asked_frame;
	static long level;
	static BOOL asked;
#endif

	if (configured < 0)
	{
		configured = config_integer("display.anisotropic_filtering");
#ifdef HALO_ANDROID
		if (xgpu_capabilities.anisotropy)
			glGetIntegerv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &maximum);
#else
		glGetIntegerv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &maximum);
#endif
		if (maximum < 1)
			maximum = 1;
		if (configured > (long)maximum)
			configured = (long)maximum;
		if (configured < 1)
			configured = 1;
		platform_log("anisotropic filtering: %ldx (the GPU's most %dx)", configured, (int)maximum);
	}
#ifdef HALO_ANDROID
	if (!asked || asked_frame != device.frame)
	{
		long chosen = host_settings_texture_filter();

		if (chosen <= 0)
			chosen = configured;
		if (chosen > (long)maximum)
			chosen = (long)maximum;
		if (chosen < 1)
			chosen = 1;
		if (asked && chosen != level)
			platform_log("anisotropic filtering: %ldx from the menu (the GPU's most %dx)", chosen, (int)maximum);
		level = chosen;
		asked_frame = device.frame;
		asked = TRUE;
	}
	return (DWORD)level;
#else
	return (DWORD)configured;
#endif
}

/* hires: a high-res HUD texture (hud_hires.h), drawn smaller than it is, so
filtered and from its mip levels whatever the game asks: the HUD's meters are
point sampled for one player, to keep the Xbox bitmaps' texels sharp.
rendered: a render target the game draws into */
static void configure_sampler(int stage, BOOL mipmapped, BOOL hires, BOOL rendered)
{
	/* the texture stage state each sampler was last configured from */
	static DWORD configured[D3DTSS_MAXSTAGES][11];
	static BOOL configured_valid[D3DTSS_MAXSTAGES];
	GLuint sampler = device.samplers[stage];
	DWORD *state = D3D__TextureState[stage];
	DWORD min_filter = hires ? D3DTEXF_LINEAR : state[D3DTSS_MINFILTER];
	DWORD mip_filter = hires ? D3DTEXF_LINEAR : mipmapped ? state[D3DTSS_MIPFILTER] : D3DTEXF_NONE;
	DWORD mag_filter = hires ? D3DTEXF_LINEAR : state[D3DTSS_MAGFILTER];
	DWORD maximum_mip_level = hires ? 0 : state[D3DTSS_MAXMIPLEVEL];
	DWORD lod_bias = hires ? 0 : state[D3DTSS_MIPMAPLODBIAS];
	DWORD maximum_anisotropy = state[D3DTSS_MAXANISOTROPY];
	GLenum minification;
	float border[4];
	DWORD inputs[11];

	inputs[1] = mip_filter;
	inputs[2] = mag_filter;
	inputs[3] = state[D3DTSS_ADDRESSU];
	inputs[4] = state[D3DTSS_ADDRESSV];
	inputs[5] = state[D3DTSS_ADDRESSW];
	inputs[6] = lod_bias;
	inputs[7] = maximum_mip_level;
	/* (display.anisotropic_filtering, over the game's linear filtering of
	the maps' textures with mip levels; not of what the game renders, the
	water's ripples, whose finer levels seen far off are noise) */
	if (!hires && mipmapped && !rendered && mip_filter != D3DTEXF_NONE &&
		(min_filter == D3DTEXF_LINEAR || min_filter == D3DTEXF_ANISOTROPIC) && anisotropic_filtering() > 1)
	{
		min_filter = D3DTEXF_ANISOTROPIC;
		if (maximum_anisotropy < anisotropic_filtering())
			maximum_anisotropy = anisotropic_filtering();
	}
	inputs[0] = min_filter;
	inputs[8] = maximum_anisotropy;
	inputs[9] = state[D3DTSS_BORDERCOLOR];
	inputs[10] = hires;
	if (configured_valid[stage] && !memcmp(configured[stage], inputs, sizeof(inputs)))
		return;
	memcpy(configured[stage], inputs, sizeof(inputs));
	configured_valid[stage] = TRUE;

	if (min_filter == D3DTEXF_POINT)
		minification = mip_filter == D3DTEXF_NONE ? GL_NEAREST :
			mip_filter == D3DTEXF_POINT ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_LINEAR;
	else
		minification = mip_filter == D3DTEXF_NONE ? GL_LINEAR :
			mip_filter == D3DTEXF_POINT ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR_MIPMAP_LINEAR;
	glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, (GLint)minification);
	glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, mag_filter == D3DTEXF_POINT ? GL_NEAREST : GL_LINEAR);
	glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, (GLint)address_mode(state[D3DTSS_ADDRESSU]));
	glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, (GLint)address_mode(state[D3DTSS_ADDRESSV]));
	glSamplerParameteri(sampler, GL_TEXTURE_WRAP_R, (GLint)address_mode(state[D3DTSS_ADDRESSW]));
#ifdef HALO_ANDROID
	/* ES has no sampler LOD bias; the pixel shader applies it
	(texture_lod_bias) */
	glSamplerParameterf(sampler, GL_TEXTURE_MIN_LOD, (float)maximum_mip_level);
	if (xgpu_capabilities.anisotropy)
		glSamplerParameterf(sampler, GL_TEXTURE_MAX_ANISOTROPY_EXT,
			(min_filter == D3DTEXF_ANISOTROPIC && maximum_anisotropy > 1) ? (float)maximum_anisotropy : 1.0f);
	if (xgpu_capabilities.border_clamp)
	{
		color_to_vec4(state[D3DTSS_BORDERCOLOR], border);
		glSamplerParameterfv(sampler, GL_TEXTURE_BORDER_COLOR, border);
	}
#else
	glSamplerParameterf(sampler, GL_TEXTURE_LOD_BIAS, dword_to_float(lod_bias));
	glSamplerParameterf(sampler, GL_TEXTURE_MIN_LOD, (float)maximum_mip_level);
	glSamplerParameterf(sampler, GL_TEXTURE_MAX_ANISOTROPY,
		(min_filter == D3DTEXF_ANISOTROPIC && maximum_anisotropy > 1) ? (float)maximum_anisotropy : 1.0f);
	color_to_vec4(state[D3DTSS_BORDERCOLOR], border);
	glSamplerParameterfv(sampler, GL_TEXTURE_BORDER_COLOR, border);
#endif
}


/* ---------- render targets sampled with their mip chain

The game renders some textures one mip level at a time, each level being a
surface of its own (the water's ripple map). Sampling such a texture needs
every level in one GL texture, so the levels' render targets are copied into
a mipmapped composite whenever it is bound. */

struct mip_composite
{
	struct mip_composite *next;
	unsigned long data, width, height, levels;
	GLuint texture;
};

static struct mip_composite *mip_composites;

#ifdef HALO_ANDROID
static GLuint framebuffer_get(GLuint color, GLuint depth);

/* glCopyImageSubData for ES 3.0/3.1 contexts without the extension */
static void copy_level_by_blit(GLuint source, GLuint destination, GLint level, GLsizei width, GLsizei height)
{
	static GLuint draw_framebuffer;

	if (!draw_framebuffer)
		glGenFramebuffers(1, &draw_framebuffer);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer_get(source, 0));
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_framebuffer);
	glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, destination, level);
	glDisable(GL_SCISSOR_TEST);
	glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	/* the blit bypasses the cached state, so the next draw must re-apply it */
	xgpu_gl_state_invalidate();
}
#endif

static GLuint mip_composite_get(const struct xgpu_texture_description *description, unsigned long data)
{
	struct mip_composite *composite;
	unsigned long level, rendered_levels = 0;

	for (composite = mip_composites; composite; composite = composite->next)
	{
		if (composite->data == data && composite->width == description->width &&
			composite->height == description->height && composite->levels == description->levels)
		{
			break;
		}
	}
	if (!composite)
	{
		composite = calloc(1, sizeof(*composite));
		composite->data = data;
		composite->width = description->width;
		composite->height = description->height;
		composite->levels = description->levels;
		glGenTextures(1, &composite->texture);
		glBindTexture(GL_TEXTURE_2D, composite->texture);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)description->levels - 1);
		for (level = 0; level < description->levels; level++)
		{
			GLsizei width = (GLsizei)(description->width >> level ? description->width >> level : 1);
			GLsizei height = (GLsizei)(description->height >> level ? description->height >> level : 1);

			glTexImage2D(GL_TEXTURE_2D, (GLint)level, GL_RGBA8, width, height, 0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
		}
		composite->next = mip_composites;
		mip_composites = composite;
	}
	for (level = 0; level < description->levels; level++)
	{
		unsigned long width = description->width >> level ? description->width >> level : 1;
		unsigned long height = description->height >> level ? description->height >> level : 1;
		struct xgpu_render_target *target =
			xgpu_render_target_find(data + xgpu_texture_level_offset(description, level));

		if (!target || target->width != width || target->height != height ||
			target->gl_width != width || target->gl_height != height)
			break;
#ifdef HALO_ANDROID
		if (!xgpu_capabilities.copy_image)
		{
			copy_level_by_blit(target->texture, composite->texture, (GLint)level, (GLsizei)width, (GLsizei)height);
		}
		else
#endif
		glCopyImageSubData(target->texture, GL_TEXTURE_2D, 0, 0, 0, 0,
			composite->texture, GL_TEXTURE_2D, (GLint)level, 0, 0, 0, (GLsizei)width, (GLsizei)height, 1);
		rendered_levels++;
#ifdef HALO_ANDROID
		frame_profile.copies++;
#endif
	}
	glBindTexture(GL_TEXTURE_2D, composite->texture);
	/* levels the game did not render come from the ones it did */
	if (rendered_levels < description->levels)
	{
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, rendered_levels ? (GLint)rendered_levels - 1 : 0);
		glGenerateMipmap(GL_TEXTURE_2D);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
	}
	xgpu_gl_state_invalidate();
	return composite->texture;
}

static void bind_textures(struct nv2a_pixel_shader_key *key, float texture_scale[4][4])
{
	/* Bind only after resolving every stage, since texture uploads can
	overwrite the active unit's binding. */
	GLenum gl_targets[D3DTSS_MAXSTAGES];
	GLuint gl_textures[D3DTSS_MAXSTAGES];
	int stage;

	for (stage = 0; stage < D3DTSS_MAXSTAGES; stage++)
	{
		D3DBaseTexture *texture = device.textures[stage];
		unsigned long mode = stage_texture_mode(stage);

		texture_scale[stage][0] = texture_scale[stage][1] = 1.0f;
		texture_scale[stage][2] = texture_scale[stage][3] = 1.0f;
		if (!texture || !texture->Data || mode == 0 || mode == 0x04 || mode == 0x05 || mode == 0x11)
		{
			gl_targets[stage] = GL_TEXTURE_2D;
			gl_textures[stage] = 0;
			key->sampler_type[stage] = mode == 0x11 ? _xgpu_sampler_2d : _xgpu_sampler_none;
			continue;
		}
		{
			struct xgpu_render_target *target = xgpu_render_target_find(texture->Data);
			struct xgpu_texture_description description;
			GLenum gl_target;
			GLuint gl_texture;

			if (target)
			{
				xgpu_texture_describe(texture->Format, texture->Size, &description);
				gl_texture = target->texture;
				gl_target = GL_TEXTURE_2D;
				if (description.linear)
				{
					texture_scale[stage][0] = 1.0f / (float)target->width;
					texture_scale[stage][1] = 1.0f / (float)target->height;
				}
				if (!description.linear && !description.cube_map && description.levels > 1 &&
					target->width == description.width && target->height == description.height)
					gl_texture = mip_composite_get(&description, texture->Data);
				else
					description.levels = 1;
			}
			else
			{
				const D3DCOLOR *palette = device.palettes[stage] && device.palettes[stage]->Data ?
					(const D3DCOLOR *)PLATFORM_PHYSICAL_TO_VIRTUAL(device.palettes[stage]->Data) : NULL;

				gl_texture = xgpu_texture_get((const DWORD *)texture, palette, &gl_target, &description);
				if (description.linear)
				{
					texture_scale[stage][0] = 1.0f / (float)description.width;
					texture_scale[stage][1] = 1.0f / (float)description.height;
				}
			}
			gl_targets[stage] = gl_target;
			gl_textures[stage] = gl_texture;
			state_sampler(stage, device.samplers[stage]);
			configure_sampler(stage, description.levels > 1, description.hires, target != NULL);
			if (stage == 0)
				key->coverage_alpha = description.hires_coverage != FALSE;
			key->sampler_type[stage] = gl_target == GL_TEXTURE_CUBE_MAP ? _xgpu_sampler_cube :
				gl_target == GL_TEXTURE_3D ? _xgpu_sampler_3d : _xgpu_sampler_2d;
		}
	}
	for (stage = 0; stage < D3DTSS_MAXSTAGES; stage++)
		state_texture(stage, gl_targets[stage], gl_textures[stage]);
}

static GLenum stencil_operation(DWORD operation)
{
	/* Xbox stencil operations are the GL enumerants, plus 0 for ZERO */
	return operation ? (GLenum)operation : GL_ZERO;
}

static GLenum blend_equation(DWORD operation)
{
	switch (operation)
	{
	case D3DBLENDOP_SUBTRACT: return GL_FUNC_SUBTRACT;
	case D3DBLENDOP_REVSUBTRACT:
	case D3DBLENDOP_REVSUBTRACTSIGNED: return GL_FUNC_REVERSE_SUBTRACT;
	case D3DBLENDOP_MIN: return GL_MIN;
	case D3DBLENDOP_MAX: return GL_MAX;
	default: return GL_FUNC_ADD;
	}
}

static void apply_raster_state(BOOL has_depth)
{
	DWORD *rs = D3D__RenderState;
	DWORD write = rs[D3DRS_COLORWRITEENABLE];
	GLint viewport[4];
	GLint scissor[4];
	float depth_range[2];
	unsigned char color_mask;
	BOOL depth_test = has_depth && rs[D3DRS_ZENABLE];

	viewport[0] = target_pixel((float)device.viewport.X, 0);
	viewport[1] = target_pixel((float)device.viewport.Y, 1);
	viewport[2] = target_pixel((float)(device.viewport.X + device.viewport.Width), 0) - viewport[0];
	viewport[3] = target_pixel((float)(device.viewport.Y + device.viewport.Height), 1) - viewport[1];
	if (memcmp(gl_state.viewport, viewport, sizeof(viewport)))
	{
		memcpy(gl_state.viewport, viewport, sizeof(viewport));
		glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
	}
	/* the game never issues a scissor rectangle, and the NV2A scissor register
	defaults to the viewport, so fragment clipping follows the viewport: this is
	what keeps a split-screen window's geometry from bleeding across the divider */
	/* (glScissor takes the corner and the size, as glViewport does) */
	memcpy(scissor, viewport, sizeof(scissor));
	if (memcmp(gl_state.scissor, scissor, sizeof(scissor)))
	{
		memcpy(gl_state.scissor, scissor, sizeof(scissor));
		glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
	}
	state_enable(&gl_state.scissor_test, GL_SCISSOR_TEST, scissor[2] > 0 && scissor[3] > 0);
	depth_range[0] = device.viewport.MinZ;
	depth_range[1] = device.viewport.MaxZ;
	if (memcmp(gl_state.depth_range, depth_range, sizeof(depth_range)))
	{
		memcpy(gl_state.depth_range, depth_range, sizeof(depth_range));
		glDepthRange(depth_range[0], depth_range[1]);
	}

	state_enable(&gl_state.depth_test, GL_DEPTH_TEST, depth_test);
	if (depth_test)
	{
		GLenum function = rs[D3DRS_ZFUNC] ? (GLenum)rs[D3DRS_ZFUNC] : GL_NEVER;

		if (gl_state.depth_function != function)
		{
			gl_state.depth_function = function;
			glDepthFunc(function);
		}
	}
	{
		unsigned char mask = depth_test && rs[D3DRS_ZWRITEENABLE] ? 1 : 0;

		if (gl_state.depth_mask != mask)
		{
			gl_state.depth_mask = mask;
			glDepthMask(mask ? GL_TRUE : GL_FALSE);
		}
	}

	state_enable(&gl_state.stencil_test, GL_STENCIL_TEST, has_depth && rs[D3DRS_STENCILENABLE]);
	if (has_depth && rs[D3DRS_STENCILENABLE])
	{
		GLenum function = rs[D3DRS_STENCILFUNC] ? (GLenum)rs[D3DRS_STENCILFUNC] : GL_NEVER;
		GLenum operations[3];

		if (gl_state.stencil_function != function || gl_state.stencil_reference != (GLint)rs[D3DRS_STENCILREF] ||
			gl_state.stencil_value_mask != rs[D3DRS_STENCILMASK])
		{
			gl_state.stencil_function = function;
			gl_state.stencil_reference = (GLint)rs[D3DRS_STENCILREF];
			gl_state.stencil_value_mask = rs[D3DRS_STENCILMASK];
			glStencilFunc(function, (GLint)rs[D3DRS_STENCILREF], rs[D3DRS_STENCILMASK]);
		}
		operations[0] = stencil_operation(rs[D3DRS_STENCILFAIL]);
		operations[1] = stencil_operation(rs[D3DRS_STENCILZFAIL]);
		operations[2] = stencil_operation(rs[D3DRS_STENCILPASS]);
		if (memcmp(gl_state.stencil_operations, operations, sizeof(operations)))
		{
			memcpy(gl_state.stencil_operations, operations, sizeof(operations));
			glStencilOp(operations[0], operations[1], operations[2]);
		}
		if (gl_state.stencil_write_mask != rs[D3DRS_STENCILWRITEMASK])
		{
			gl_state.stencil_write_mask = rs[D3DRS_STENCILWRITEMASK];
			glStencilMask(rs[D3DRS_STENCILWRITEMASK]);
		}
	}

	state_enable(&gl_state.blend, GL_BLEND, rs[D3DRS_ALPHABLENDENABLE] != 0);
	if (rs[D3DRS_ALPHABLENDENABLE])
	{
		GLenum equation = blend_equation(rs[D3DRS_BLENDOP]);
		float blend_color[4];

		if (gl_state.blend_source != (GLenum)rs[D3DRS_SRCBLEND] ||
			gl_state.blend_destination != (GLenum)rs[D3DRS_DESTBLEND])
		{
			gl_state.blend_source = (GLenum)rs[D3DRS_SRCBLEND];
			gl_state.blend_destination = (GLenum)rs[D3DRS_DESTBLEND];
			glBlendFunc(gl_state.blend_source, gl_state.blend_destination);
		}
		if (gl_state.blend_equation != equation)
		{
			gl_state.blend_equation = equation;
			glBlendEquation(equation);
		}
		color_to_vec4(rs[D3DRS_BLENDCOLOR], blend_color);
		if (memcmp(gl_state.blend_color, blend_color, sizeof(blend_color)))
		{
			memcpy(gl_state.blend_color, blend_color, sizeof(blend_color));
			glBlendColor(blend_color[0], blend_color[1], blend_color[2], blend_color[3]);
		}
	}
	color_mask = (unsigned char)(((write & D3DCOLORWRITEENABLE_RED) ? 1 : 0) | ((write & D3DCOLORWRITEENABLE_GREEN) ? 2 : 0) |
		((write & D3DCOLORWRITEENABLE_BLUE) ? 4 : 0) | ((write & D3DCOLORWRITEENABLE_ALPHA) ? 8 : 0));
	if (gl_state.color_mask != color_mask)
	{
		gl_state.color_mask = color_mask;
		glColorMask((color_mask & 1) != 0, (color_mask & 2) != 0, (color_mask & 4) != 0, (color_mask & 8) != 0);
	}

	/* the cull mode names the winding to discard; FRONTFACE names the
	front winding */
	state_enable(&gl_state.cull_face, GL_CULL_FACE, rs[D3DRS_CULLMODE] != D3DCULL_NONE);
	if (rs[D3DRS_CULLMODE] != D3DCULL_NONE)
	{
#ifdef HALO_ANDROID
		/* the vertex shader flips y in clip space, which (unlike desktop
		GL's upper-left clip origin) also flips the winding */
		GLenum front_face = rs[D3DRS_FRONTFACE] == D3DFRONT_CCW ? GL_CW : GL_CCW;
#else
		GLenum front_face = rs[D3DRS_FRONTFACE] == D3DFRONT_CCW ? GL_CCW : GL_CW;
#endif
		GLenum cull_mode = rs[D3DRS_CULLMODE] == rs[D3DRS_FRONTFACE] ? GL_FRONT : GL_BACK;

		if (gl_state.front_face != front_face)
		{
			gl_state.front_face = front_face;
			glFrontFace(front_face);
		}
		if (gl_state.cull_mode != cull_mode)
		{
			gl_state.cull_mode = cull_mode;
			glCullFace(cull_mode);
		}
	}
#ifndef HALO_ANDROID
	/* ES draws filled polygons only (wireframe is a debug mode) */
	{
		GLenum polygon_mode = rs[D3DRS_FILLMODE] == D3DFILL_WIREFRAME ? GL_LINE :
			rs[D3DRS_FILLMODE] == D3DFILL_POINT ? GL_POINT : GL_FILL;

		if (gl_state.polygon_mode != polygon_mode)
		{
			gl_state.polygon_mode = polygon_mode;
			glPolygonMode(GL_FRONT_AND_BACK, polygon_mode);
		}
	}
#endif

	/* D3DRS_ZBIAS is expressed in these states (D3DDevice_SetRenderState_ZBias) */
	state_enable(&gl_state.offset_fill, GL_POLYGON_OFFSET_FILL, rs[D3DRS_SOLIDOFFSETENABLE] != 0);
#ifndef HALO_ANDROID
	state_enable(&gl_state.offset_line, GL_POLYGON_OFFSET_LINE, rs[D3DRS_SOLIDOFFSETENABLE] != 0);
#endif
	if (rs[D3DRS_SOLIDOFFSETENABLE])
	{
		float offset[2];

		offset[0] = dword_to_float(rs[D3DRS_POLYGONOFFSETZSLOPESCALE]);
		offset[1] = dword_to_float(rs[D3DRS_POLYGONOFFSETZOFFSET]);
		if (memcmp(gl_state.polygon_offset, offset, sizeof(offset)))
		{
			memcpy(gl_state.polygon_offset, offset, sizeof(offset));
			glPolygonOffset(offset[0], offset[1]);
		}
	}
}

#ifdef HALO_ANDROID
/* ES has no debug callback in 3.0; debug.gl_debug polls glGetError around
each draw instead, reporting each distinct error a few times */
static void gl_check_errors(const char *where)
{
	static int enabled = -1;
	static unsigned long reports;
	GLenum error;

	if (enabled < 0)
		enabled = config_boolean("debug.gl_debug");
	if (!enabled)
		return;
	while ((error = glGetError()) != GL_NO_ERROR)
	{
		if (reports++ < 200)
			platform_log("GL error %04x at %s (frame %lu)", (unsigned)error, where, device.frame);
	}
}
#else
#define gl_check_errors(where) ((void)0)
#endif

/* the uniforms of the latest draws, converted from these inputs; the serial
counts the conversions */
#define DRAW_UNIFORM_INPUT_COUNT (4 + 4 + 16 + 1 + 16 + 2 + 4 + 1 + 1 + 7 * D3DTSS_MAXSTAGES)

static DWORD draw_uniform_inputs[DRAW_UNIFORM_INPUT_COUNT];
static struct draw_uniforms draw_uniforms;
static unsigned long draw_uniforms_serial;

/* sets a program's uniform unless it already holds value */
static void uniform_vec4(GLint location, float *shadow, const float *value, int count)
{
	if (location < 0 || !memcmp(shadow, value, (size_t)count * 4 * sizeof(float)))
		return;
	memcpy(shadow, value, (size_t)count * 4 * sizeof(float));
	glUniform4fv(location, count, value);
}

static void uniform_float(GLint location, float *shadow, float value)
{
	if (location < 0 || !memcmp(shadow, &value, sizeof(value)))
		return;
	*shadow = value;
	glUniform1f(location, value);
}

static struct program_entry *prepare_draw(BOOL immediate)
{
	struct vertex_shader_object *program = current_program();
	struct nv2a_pixel_shader_key key;
	struct program_entry *entry;
	struct draw_uniforms uniforms;
	BOOL has_depth = FALSE;
	int stage;

	if (!device.gl_ready || !program || !device.vertex_shader || !program->instructions)
	{
		stats.skipped_no_program++;
		return NULL;
	}
	{
		const char *skip = debug_settings.skip_vertex_shaders;

		while (skip && *skip)
		{
			if ((unsigned long)atol(skip) == program->id)
				return NULL;
			skip = strchr(skip, ',');
			if (skip)
				skip++;
		}
	}
	if (!bind_targets(&has_depth))
	{
		stats.skipped_no_target++;
		return NULL;
	}
	apply_raster_state(has_depth);

	memset(&key, 0, sizeof(key));
	memcpy(key.combiner_state, D3D__RenderState, sizeof(key.combiner_state));
	/* constants are uniforms, not part of the program */
	memset(&key.combiner_state[D3DRS_PSCONSTANT0_0], 0, 16 * sizeof(DWORD));
	key.combiner_state[D3DRS_PSFINALCOMBINERCONSTANT0] = 0;
	key.combiner_state[D3DRS_PSFINALCOMBINERCONSTANT1] = 0;
	key.texture_modes = D3D__RenderState[D3DRS_PSTEXTUREMODES];
	bind_textures(&key, uniforms.texture_scale);
	for (stage = 0; stage < D3DTSS_MAXSTAGES; stage++)
	{
		key.alpha_kill[stage] = D3D__TextureState[stage][D3DTSS_ALPHAKILL] == D3DTALPHAKILL_ENABLE;
		key.color_sign[stage] = (unsigned char)((D3D__TextureState[stage][D3DTSS_COLORSIGN] >> 28) & 0xf);
	}
	/* (only with the meter's blend: hud_hires.h, nv2a_pixel_shader_key) */
	key.coverage_alpha = key.coverage_alpha && D3D__RenderState[D3DRS_ALPHABLENDENABLE] &&
		D3D__RenderState[D3DRS_SRCBLEND] == D3DBLEND_CONSTANTCOLOR &&
		D3D__RenderState[D3DRS_DESTBLEND] == D3DBLEND_SRCALPHA;
	key.alpha_test_function = D3D__RenderState[D3DRS_ALPHATESTENABLE] ? D3D__RenderState[D3DRS_ALPHAFUNC] : 0;
	key.fog_enable = D3D__RenderState[D3DRS_FOGENABLE] != 0;
	key.fog_table_mode = (unsigned char)D3D__RenderState[D3DRS_FOGTABLEMODE];
#ifdef HALO_ANDROID
	key.count_samples = device.visibility_test_active && xgpu_capabilities.atomic_counters && device.counter_test;
#endif

	entry = program_get(vertex_shader_get(program, immediate), fragment_shader_get(&key));
	if (!entry)
	{
		stats.skipped_link++;
		gl_check_errors("program");
		return NULL;
	}
	gl_check_errors("state");
	if (immediate)
		stats.immediate_draws++;
	else
		stats.draws++;
#ifdef HALO_ANDROID
	if (frame_profile.first_draw <= 0.0)
		frame_profile.first_draw = hitch_now();
#endif
	state_program(entry->program);
#ifdef HALO_ANDROID
	if (key.count_samples && device.visibility_deferred)
		glBindBufferRange(GL_ATOMIC_COUNTER_BUFFER, 0, device.deferred_counters[device.buffer_ring],
			(GLintptr)(device.deferred_active * sizeof(GLuint)), sizeof(GLuint));
	else if (key.count_samples)
		glBindBufferRange(GL_ATOMIC_COUNTER_BUFFER, 0, device.visibility_counters,
			(GLintptr)(device.counter_active * sizeof(GLuint)), sizeof(GLuint));
#endif

	if (entry->constants >= 0 && entry->constants_serial != constants_serial)
	{
		unsigned long first = entry->constant_count, last = 0, index;

		if (entry->constants_serial == constants_checkpoint_serial &&
			constants_checkpoint_last < entry->constant_count)
		{
			if (constants_checkpoint_first <= constants_checkpoint_last)
			{
				first = constants_checkpoint_first;
				last = constants_checkpoint_last;
			}
		}
		else if (constants_serial - entry->constants_serial <= XGPU_VERTEX_CONSTANT_COUNT)
		{
			unsigned long long serial;

			for (serial = entry->constants_serial + 1; serial <= constants_serial; serial++)
			{
				index = constant_log[serial % CONSTANT_LOG_SIZE];
				if (index >= entry->constant_count)
					continue;
				if (first > index)
					first = index;
				if (last < index)
					last = index;
			}
		}
		else
		{
			for (index = 0; index < entry->constant_count; index++)
			{
				if (constant_serials[index] > entry->constants_serial)
				{
					if (first > index)
						first = index;
					last = index;
				}
			}
		}
		if (first < entry->constant_count)
		{
			if (entry->constants_consecutive)
				glUniform4fv(entry->constants + (GLint)first, (GLsizei)(last - first + 1), device.constants[first]);
			else
				glUniform4fv(entry->constants, XGPU_VERTEX_CONSTANT_COUNT, &device.constants[0][0]);
		}
		entry->constants_serial = constants_serial;
		constants_checkpoint_serial = constants_serial;
		constants_checkpoint_first = XGPU_VERTEX_CONSTANT_COUNT;
		constants_checkpoint_last = 0;
	}

	/* the state the other uniforms come from: most draws share it with the
	draw before them, and so share its uniforms */
	{
		DWORD inputs[DRAW_UNIFORM_INPUT_COUNT];
		unsigned long count = 0;

		memcpy(&inputs[count], device.viewport_scale, sizeof(device.viewport_scale));
		count += 4;
		memcpy(&inputs[count], device.viewport_offset, sizeof(device.viewport_offset));
		count += 4;
		memcpy(&inputs[count], uniforms.texture_scale, sizeof(uniforms.texture_scale));
		count += 16;
		inputs[count++] = D3D__RenderState[D3DRS_POINTSIZE];
		for (stage = 0; stage < 8; stage++)
		{
			inputs[count++] = D3D__RenderState[D3DRS_PSCONSTANT0_0 + stage];
			inputs[count++] = D3D__RenderState[D3DRS_PSCONSTANT1_0 + stage];
		}
		inputs[count++] = D3D__RenderState[D3DRS_PSFINALCOMBINERCONSTANT0];
		inputs[count++] = D3D__RenderState[D3DRS_PSFINALCOMBINERCONSTANT1];
		inputs[count++] = D3D__RenderState[D3DRS_FOGCOLOR];
		inputs[count++] = D3D__RenderState[D3DRS_FOGSTART];
		inputs[count++] = D3D__RenderState[D3DRS_FOGEND];
		inputs[count++] = D3D__RenderState[D3DRS_FOGDENSITY];
		inputs[count++] = D3D__RenderState[D3DRS_ALPHAREF];
		inputs[count++] = (DWORD)UI_OFFSET;
		for (stage = 0; stage < D3DTSS_MAXSTAGES; stage++)
		{
			DWORD *state = D3D__TextureState[stage];

			inputs[count++] = state[D3DTSS_BUMPENVMAT00];
			inputs[count++] = state[D3DTSS_BUMPENVMAT01];
			inputs[count++] = state[D3DTSS_BUMPENVMAT10];
			inputs[count++] = state[D3DTSS_BUMPENVMAT11];
			inputs[count++] = state[D3DTSS_BUMPENVLSCALE];
			inputs[count++] = state[D3DTSS_BUMPENVLOFFSET];
			inputs[count++] = state[D3DTSS_MIPMAPLODBIAS];
		}
		if (!draw_uniforms_serial || memcmp(inputs, draw_uniform_inputs, sizeof(inputs)))
		{
			struct draw_uniforms *converted = &draw_uniforms;

			memcpy(draw_uniform_inputs, inputs, sizeof(inputs));
			draw_uniforms_serial++;
			memcpy(converted->viewport_scale, device.viewport_scale, sizeof(converted->viewport_scale));
			memcpy(converted->viewport_offset, device.viewport_offset, sizeof(converted->viewport_offset));
			memcpy(converted->texture_scale, uniforms.texture_scale, sizeof(converted->texture_scale));
			converted->point_size = D3D__RenderState[D3DRS_POINTSIZE] ?
				dword_to_float(D3D__RenderState[D3DRS_POINTSIZE]) : 1.0f;
			for (stage = 0; stage < 8; stage++)
			{
				color_to_vec4(D3D__RenderState[D3DRS_PSCONSTANT0_0 + stage], converted->ps_c0[stage]);
				color_to_vec4(D3D__RenderState[D3DRS_PSCONSTANT1_0 + stage], converted->ps_c1[stage]);
			}
			color_to_vec4(D3D__RenderState[D3DRS_PSFINALCOMBINERCONSTANT0], converted->ps_final_c0);
			color_to_vec4(D3D__RenderState[D3DRS_PSFINALCOMBINERCONSTANT1], converted->ps_final_c1);
			color_to_vec4(D3D__RenderState[D3DRS_FOGCOLOR], converted->fog_color);
			converted->fog_parameters[0] = dword_to_float(D3D__RenderState[D3DRS_FOGSTART]);
			converted->fog_parameters[1] = dword_to_float(D3D__RenderState[D3DRS_FOGEND]);
			converted->fog_parameters[2] = dword_to_float(D3D__RenderState[D3DRS_FOGDENSITY]);
			converted->fog_parameters[3] = 0.0f;
			converted->alpha_reference = (float)(D3D__RenderState[D3DRS_ALPHAREF] & 0xff);
			for (stage = 0; stage < D3DTSS_MAXSTAGES; stage++)
			{
				DWORD *state = D3D__TextureState[stage];

				converted->bump_matrix[stage][0] = dword_to_float(state[D3DTSS_BUMPENVMAT00]);
				converted->bump_matrix[stage][1] = dword_to_float(state[D3DTSS_BUMPENVMAT01]);
				converted->bump_matrix[stage][2] = dword_to_float(state[D3DTSS_BUMPENVMAT10]);
				converted->bump_matrix[stage][3] = dword_to_float(state[D3DTSS_BUMPENVMAT11]);
				converted->bump_luminance[stage][0] = dword_to_float(state[D3DTSS_BUMPENVLSCALE]);
				converted->bump_luminance[stage][1] = dword_to_float(state[D3DTSS_BUMPENVLOFFSET]);
				converted->bump_luminance[stage][2] = converted->bump_luminance[stage][3] = 0.0f;
				converted->texture_lod_bias[stage] = dword_to_float(state[D3DTSS_MIPMAPLODBIAS]);
			}
			converted->screen_offset = (float)UI_OFFSET;
		}
	}
	/* and a program that has had them since needs none of them */
	if (entry->uniforms_serial == draw_uniforms_serial)
		return entry;
	entry->uniforms_serial = draw_uniforms_serial;
	uniform_vec4(entry->viewport_scale, entry->uniforms.viewport_scale, draw_uniforms.viewport_scale, 1);
	uniform_vec4(entry->viewport_offset, entry->uniforms.viewport_offset, draw_uniforms.viewport_offset, 1);
	uniform_float(entry->point_size, &entry->uniforms.point_size, draw_uniforms.point_size);
	uniform_vec4(entry->ps_c0, entry->uniforms.ps_c0[0], draw_uniforms.ps_c0[0], 8);
	uniform_vec4(entry->ps_c1, entry->uniforms.ps_c1[0], draw_uniforms.ps_c1[0], 8);
	uniform_vec4(entry->ps_final_c0, entry->uniforms.ps_final_c0, draw_uniforms.ps_final_c0, 1);
	uniform_vec4(entry->ps_final_c1, entry->uniforms.ps_final_c1, draw_uniforms.ps_final_c1, 1);
	uniform_vec4(entry->fog_color, entry->uniforms.fog_color, draw_uniforms.fog_color, 1);
	uniform_vec4(entry->fog_parameters, entry->uniforms.fog_parameters, draw_uniforms.fog_parameters, 1);
	uniform_float(entry->alpha_reference, &entry->uniforms.alpha_reference, draw_uniforms.alpha_reference);
	uniform_vec4(entry->bump_matrix, entry->uniforms.bump_matrix[0], draw_uniforms.bump_matrix[0], 4);
	uniform_vec4(entry->bump_luminance, entry->uniforms.bump_luminance[0], draw_uniforms.bump_luminance[0], 4);
	uniform_vec4(entry->texture_scale, entry->uniforms.texture_scale[0], draw_uniforms.texture_scale[0], 4);
	uniform_float(entry->screen_offset, &entry->uniforms.screen_offset, draw_uniforms.screen_offset);
	uniform_vec4(entry->texture_lod_bias, entry->uniforms.texture_lod_bias, draw_uniforms.texture_lod_bias, 1);
	return entry;
}

/* ---------- tracing (debug.gpu_trace_frame) */

static BOOL trace_frame(void)
{
	static long frame = -2;

	if (frame == -2)
		frame = config_integer("debug.gpu_trace_frame");
	return frame >= 0 && device.frame == (unsigned long)frame;
}

static void trace_draw(const char *kind, D3DPRIMITIVETYPE type, unsigned long count, const float *first_vertex)
{
	struct vertex_shader_object *program = current_program();
	DWORD *rs = D3D__RenderState;

	if (!trace_frame())
		return;
	platform_log("%s type %d count %lu vs %lu (decl %lu) vp %lu,%lu %lux%lu z%.2f-%.2f zen %lu zw %lu zf %lx blend %lu %lx/%lx cull %lx cw %08lx tm %05lx cc %lx fin %08lx/%08lx at %lu/%lx",
		kind, type, count, program ? program->id : 0, device.vertex_shader ? device.vertex_shader->id : 0,
		device.viewport.X, device.viewport.Y, device.viewport.Width, device.viewport.Height,
		device.viewport.MinZ, device.viewport.MaxZ, rs[D3DRS_ZENABLE], rs[D3DRS_ZWRITEENABLE], rs[D3DRS_ZFUNC],
		rs[D3DRS_ALPHABLENDENABLE], rs[D3DRS_SRCBLEND], rs[D3DRS_DESTBLEND], rs[D3DRS_CULLMODE],
		rs[D3DRS_COLORWRITEENABLE], rs[D3DRS_PSTEXTUREMODES], rs[D3DRS_PSCOMBINERCOUNT],
		rs[D3DRS_PSFINALCOMBINERINPUTSABCD], rs[D3DRS_PSFINALCOMBINERINPUTSEFG],
		rs[D3DRS_ALPHATESTENABLE], rs[D3DRS_ALPHAFUNC]);
	{
		int stage;

		for (stage = 0; stage < D3DTSS_MAXSTAGES; stage++)
		{
			D3DBaseTexture *texture = device.textures[stage];
			struct xgpu_texture_description description;

			if (!texture || !((D3D__RenderState[D3DRS_PSTEXTUREMODES] >> (5 * stage)) & 0x1f))
				continue;
			xgpu_texture_describe(texture->Format, texture->Size, &description);
			platform_log("    t%d: data %08lx format %08lx size %08lx -> fmt %02lx %lux%lux%lu levels %lu linear %d cube %d rt %d min %lu mip %lu bias %g maxmip %lu",
				stage, texture->Data, texture->Format, texture->Size, description.format, description.width,
				description.height, description.depth, description.levels, description.linear, description.cube_map,
				xgpu_render_target_find(texture->Data) != NULL, D3D__TextureState[stage][D3DTSS_MINFILTER],
				D3D__TextureState[stage][D3DTSS_MIPFILTER], dword_to_float(D3D__TextureState[stage][D3DTSS_MIPMAPLODBIAS]),
				D3D__TextureState[stage][D3DTSS_MAXMIPLEVEL]);
		}
	}
	platform_log("    offset enable %lu slope %g offset %g zbias %ld stencil %lu func %lx ref %lx mask %lx write %lx ops %lx/%lx/%lx",
		rs[D3DRS_SOLIDOFFSETENABLE], dword_to_float(rs[D3DRS_POLYGONOFFSETZSLOPESCALE]),
		dword_to_float(rs[D3DRS_POLYGONOFFSETZOFFSET]), (long)rs[D3DRS_ZBIAS], rs[D3DRS_STENCILENABLE],
		rs[D3DRS_STENCILFUNC], rs[D3DRS_STENCILREF], rs[D3DRS_STENCILMASK], rs[D3DRS_STENCILWRITEMASK],
		rs[D3DRS_STENCILFAIL], rs[D3DRS_STENCILZFAIL], rs[D3DRS_STENCILPASS]);
	if (config_boolean("debug.gpu_trace_constants"))
	{
		int constant;

		for (constant = 0; constant < XGPU_VERTEX_CONSTANT_COUNT; constant++)
		{
			const float *value = device.constants[constant];

			if (value[0] || value[1] || value[2] || value[3])
				platform_log("    c[%d] = %g %g %g %g", constant, value[0], value[1], value[2], value[3]);
		}
	}
	if (device.vertex_shader)
	{
		unsigned long index;

		for (index = 0; index < device.vertex_shader->element_count; index++)
		{
			const struct vertex_element *element = &device.vertex_shader->elements[index];

			platform_log("    decl v%lu: stream %lu offset %lu type %02lx", (unsigned long)element->reg,
				(unsigned long)element->stream, (unsigned long)element->offset, (unsigned long)element->type);
		}
		for (index = 0; index < XGPU_VERTEX_ATTRIBUTE_COUNT; index++)
		{
			const float *value = device.attributes[index];

			if (value[0] || value[1] || value[2] || value[3] != 1.0f)
				platform_log("    current v%lu = %g %g %g %g", index, value[0], value[1], value[2], value[3]);
		}
	}
	if (first_vertex)
	{
		int reg;

		for (reg = 0; reg < XGPU_VERTEX_ATTRIBUTE_COUNT; reg++)
		{
			const float *v = first_vertex + reg * 4;

			if (v[0] || v[1] || v[2] || v[3] != 1.0f)
				platform_log("    v%d = %g %g %g %g", reg, v[0], v[1], v[2], v[3]);
		}
	}
}


/* Mesa's GL thread queues a glBufferSubData of up to 8 KB; a larger one
first waits for everything queued before it to have run. The same bytes in
pieces are queued (all but the largest, as a map loads, which would be
thousands; Android's GL has no such thread). */
#define BUFFER_UPLOAD_PIECE 4096
#define BUFFER_UPLOAD_PIECES_MAXIMUM 16

static void buffer_upload(GLenum target, unsigned long offset, unsigned long size, const void *data)
{
#ifndef HALO_ANDROID
	if (size <= BUFFER_UPLOAD_PIECE * BUFFER_UPLOAD_PIECES_MAXIMUM)
	{
		const unsigned char *bytes = data;

		while (size)
		{
			unsigned long piece = size < BUFFER_UPLOAD_PIECE ? size : BUFFER_UPLOAD_PIECE;

			glBufferSubData(target, (GLintptr)offset, (GLsizeiptr)piece, bytes);
			offset += piece;
			bytes += piece;
			size -= piece;
		}
		return;
	}
#endif
	glBufferSubData(target, (GLintptr)offset, (GLsizeiptr)size, data);
}

/* ---------- the contiguous window in GL buffers

Vertex and index buffers live in the Xbox's contiguous memory, where most
never change once loaded. The mirror keeps a copy of that memory in GL
buffers (one per segment, created when first needed) and uploads a page
only when it is first drawn from or after the game has written it: pages
are write-protected once uploaded, as cached textures are (memory_watch.c).
Pages the game rewrites frame after frame (dynamic vertices) would fault on
every write; after a few such rewrites a page counts as volatile for a
while, and draws that use it stream their data as before. */

#define MIRROR_SEGMENT_SIZE 0x400000UL
#define MIRROR_SEGMENT_COUNT (PLATFORM_CONTIGUOUS_SIZE / MIRROR_SEGMENT_SIZE)
#define MIRROR_PAGE_SIZE 0x1000UL
#define MIRROR_PAGE_COUNT (PLATFORM_CONTIGUOUS_SIZE / MIRROR_PAGE_SIZE)
/* rewrites no more than this many frames apart ... */
#define MIRROR_REWRITE_FRAMES 2
/* ... this many times in a row make a page volatile ... */
#define MIRROR_VOLATILE_REWRITES 4
/* ... for this many frames */
#define MIRROR_VOLATILE_FRAMES 600

enum
{
	_mirror_page_absent,
	_mirror_page_present,
	_mirror_page_volatile
};

static struct
{
	GLuint buffers[MIRROR_SEGMENT_COUNT];
	unsigned char state[MIRROR_PAGE_COUNT];
	unsigned char rewrites[MIRROR_PAGE_COUNT];
	/* the page's memory_watch generation when it was uploaded */
	unsigned long generation[MIRROR_PAGE_COUNT];
	unsigned long rewritten_frame[MIRROR_PAGE_COUNT];
} mirror;

/* uploads the pages of [first, last) that are absent or stale; FALSE if one
of them turns out to be volatile */
static BOOL mirror_refresh(unsigned long first, unsigned long last)
{
	unsigned long page, run;
	BOOL volatile_page = FALSE;
	unsigned char stale[256];
	unsigned long count = last - first;

	if (count > sizeof(stale))
	{
		/* a range this long is refreshed in pieces */
		for (page = first; page < last; page += sizeof(stale))
		{
			if (!mirror_refresh(page, page + sizeof(stale) < last ? page + sizeof(stale) : last))
				return FALSE;
		}
		return TRUE;
	}
	for (page = first; page < last; page++)
	{
		BOOL written = mirror.state[page] == _mirror_page_present &&
			memory_watch_generation(PLATFORM_CONTIGUOUS_BASE + page * MIRROR_PAGE_SIZE, MIRROR_PAGE_SIZE) >
			mirror.generation[page];

		stale[page - first] = mirror.state[page] != _mirror_page_present || written;
		if (written)
		{
			if (device.frame - mirror.rewritten_frame[page] <= MIRROR_REWRITE_FRAMES)
				mirror.rewrites[page]++;
			else
				mirror.rewrites[page] = 1;
			mirror.rewritten_frame[page] = device.frame;
			if (mirror.rewrites[page] >= MIRROR_VOLATILE_REWRITES)
			{
				mirror.state[page] = _mirror_page_volatile;
				volatile_page = TRUE;
			}
		}
	}
	if (volatile_page)
		return FALSE;
	for (page = first; page < last; page = run)
	{
		unsigned long segment = page * MIRROR_PAGE_SIZE / MIRROR_SEGMENT_SIZE;
		unsigned long address, size;
		/* no queued draw can read pages uploaded for the first time */
		BOOL unused = TRUE;

		if (!stale[page - first])
		{
			run = page + 1;
			continue;
		}
		for (run = page; run < last && stale[run - first]; run++)
		{
			if (mirror.state[run] != _mirror_page_present)
			{
				mirror.rewrites[run] = 0;
				mirror.rewritten_frame[run] = device.frame;
			}
			else
			{
				unused = FALSE;
			}
		}
		address = PLATFORM_CONTIGUOUS_BASE + page * MIRROR_PAGE_SIZE;
		size = (run - page) * MIRROR_PAGE_SIZE;
		/* protect first, so a write racing with the upload is noticed */
		memory_watch_protect(address, size);
		for (; page < run; page++)
		{
			mirror.generation[page] = memory_watch_generation(PLATFORM_CONTIGUOUS_BASE + page * MIRROR_PAGE_SIZE,
				MIRROR_PAGE_SIZE);
			mirror.state[page] = _mirror_page_present;
		}
		if (!mirror.buffers[segment])
		{
			glGenBuffers(1, &mirror.buffers[segment]);
			glBindBuffer(GL_COPY_WRITE_BUFFER, mirror.buffers[segment]);
			glBufferData(GL_COPY_WRITE_BUFFER, MIRROR_SEGMENT_SIZE, NULL, GL_DYNAMIC_DRAW);
		}
		glBindBuffer(GL_COPY_WRITE_BUFFER, mirror.buffers[segment]);
#ifdef HALO_ANDROID
		/* Mali copies the whole buffer for a glBufferSubData that queued
		draws might read (see STREAM_BUFFER_RING); unused pages can be
		written without waiting for them */
		if (unused)
		{
			host_gl_buffer_write(GL_COPY_WRITE_BUFFER,
				(unsigned int)(address - PLATFORM_CONTIGUOUS_BASE - segment * MIRROR_SEGMENT_SIZE),
				(unsigned int)size, (const void *)address);
			continue;
		}
#else
		(void)unused;
#endif
		buffer_upload(GL_COPY_WRITE_BUFFER, address - PLATFORM_CONTIGUOUS_BASE - segment * MIRROR_SEGMENT_SIZE, size,
			(const void *)address);
	}
	return TRUE;
}

/* makes [address, address + size) current in the mirror, giving the buffer
that holds it, the range's offset in that buffer and the newest upload
generation of its pages (which changes whenever its contents do); FALSE if
the range is outside the window, spans two segments or is volatile */
static BOOL mirror_range(unsigned long address, unsigned long size, GLuint *buffer, unsigned long *offset,
	unsigned long *generation)
{
#ifdef HALO_ANDROID
	/* Patch42 test: the AYN captures show CPU/GPU mirror mismatches even
	 * when the recorded page generations agree. Declining this cache for
	 * BOTH vertex and index ranges selects the existing streaming path,
	 * including fresh index extents. Keep its frame fences, base-vertex
	 * handling and D3DCOLOR conversion unchanged. */
	(void)address;
	(void)size;
	(void)buffer;
	(void)offset;
	(void)generation;
	return FALSE;
#else
	unsigned long start = address - PLATFORM_CONTIGUOUS_BASE;
	unsigned long segment, first, last, page, oldest = ~0UL, newest = 0;
	BOOL present = TRUE;

	if (!size || address < PLATFORM_CONTIGUOUS_BASE || start + size > PLATFORM_CONTIGUOUS_SIZE)
		return FALSE;
	segment = start / MIRROR_SEGMENT_SIZE;
	if ((start + size - 1) / MIRROR_SEGMENT_SIZE != segment)
		return FALSE;
	first = start / MIRROR_PAGE_SIZE;
	last = (start + size - 1) / MIRROR_PAGE_SIZE + 1;
	for (page = first; page < last; page++)
	{
		if (mirror.state[page] == _mirror_page_volatile)
		{
			if (device.frame - mirror.rewritten_frame[page] < MIRROR_VOLATILE_FRAMES)
				return FALSE;
			mirror.state[page] = _mirror_page_absent;
		}
		if (mirror.state[page] != _mirror_page_present)
		{
			present = FALSE;
		}
		else
		{
			if (mirror.generation[page] < oldest)
				oldest = mirror.generation[page];
			if (mirror.generation[page] > newest)
				newest = mirror.generation[page];
		}
	}
	if (!present || memory_watch_generation(address, size) > oldest)
	{
		if (!mirror_refresh(first, last))
			return FALSE;
		for (newest = 0, page = first; page < last; page++)
		{
			if (mirror.generation[page] > newest)
				newest = mirror.generation[page];
		}
	}
	*buffer = mirror.buffers[segment];
	*offset = start - segment * MIRROR_SEGMENT_SIZE;
	if (generation)
		*generation = newest;
	stats.mirrored_bytes += size;
	return TRUE;
#endif
}

/* the smallest and largest index of an index range the mirror holds: the
same ranges are drawn frame after frame */
#define INDEX_RANGE_SLOTS 4096

static struct
{
	unsigned long address;
	unsigned long count;
	unsigned long generation;
	WORD minimum;
	WORD maximum;
} index_ranges[INDEX_RANGE_SLOTS];

static void index_extent(const WORD *indices, unsigned long count, unsigned long generation, BOOL cached,
	unsigned long *minimum, unsigned long *maximum)
{
	unsigned long slot = (((unsigned long)indices >> 1) ^ (count * 2654435761UL)) % INDEX_RANGE_SLOTS;
	unsigned long index, low = 0xffff, high = 0;

	if (cached && index_ranges[slot].address == (unsigned long)indices && index_ranges[slot].count == count &&
		index_ranges[slot].generation == generation)
	{
		*minimum = index_ranges[slot].minimum;
		*maximum = index_ranges[slot].maximum;
		return;
	}
	for (index = 0; index < count; index++)
	{
		if (indices[index] < low)
			low = indices[index];
		if (indices[index] > high)
			high = indices[index];
	}
	if (cached)
	{
		index_ranges[slot].address = (unsigned long)indices;
		index_ranges[slot].count = count;
		index_ranges[slot].generation = generation;
		index_ranges[slot].minimum = (WORD)low;
		index_ranges[slot].maximum = (WORD)high;
	}
	*minimum = low;
	*maximum = high;
}

/* ---------- vertex data */

/* makes room for size bytes of uploads, orphaning the stream buffer if it
is full. A draw reserves room for all of its streams at once: orphaning
between two of them would leave the attributes already pointed at the
buffer reading its new, empty storage. */
static void stream_reserve(unsigned long size)
{
	if (device.stream_offset + size > STREAM_BUFFER_SIZE)
	{
		/* orphan the buffer and start again */
		state_array_buffer(device.stream_buffer);
		glBufferData(GL_ARRAY_BUFFER, STREAM_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
		device.stream_offset = 0;
	}
}

static unsigned long stream_upload(const void *data, unsigned long size)
{
	unsigned long offset;
	unsigned long reserved = (size + 15) & ~15UL;

	/* Align ring reservations, not the source read: a short allocation or
	 * the end of a mapped range need not contain the padding bytes. */
	stream_reserve(reserved);
	offset = device.stream_offset;
	state_array_buffer(device.stream_buffer);
#ifdef HALO_ANDROID
	host_gl_buffer_write(GL_ARRAY_BUFFER, (unsigned int)offset, (unsigned int)size, data);
#else
	buffer_upload(GL_ARRAY_BUFFER, offset, size, data);
#endif
	device.stream_offset += reserved;
	return offset;
}

#ifdef HALO_ANDROID
/* stream_upload, with the D3DCOLOR elements of the stream turned from BGRA
into the RGBA byte order ES reads */
static unsigned long stream_upload_swizzled(const struct vertex_shader_object *declaration, unsigned long stream,
	const unsigned char *data, unsigned long size, unsigned long stride)
{
	static unsigned char *scratch;
	static unsigned long scratch_size;
	unsigned long offsets[XGPU_VERTEX_ATTRIBUTE_COUNT];
	unsigned long count = 0, index, vertex;

	for (index = 0; index < declaration->element_count; index++)
	{
		const struct vertex_element *element = &declaration->elements[index];

		if (element->stream == stream && element->type == D3DVSDT_D3DCOLOR)
			offsets[count++] = element->offset;
	}
	if (!count || !stride)
		return stream_upload(data, size);
	if (scratch_size < size)
	{
		free(scratch);
		scratch_size = size + 65536;
		scratch = malloc(scratch_size);
	}
	memcpy(scratch, data, size);
	for (vertex = 0; vertex + stride <= size; vertex += stride)
	{
		for (index = 0; index < count; index++)
		{
			unsigned char *color = scratch + vertex + offsets[index];
			unsigned char blue = color[0];

			color[0] = color[2];
			color[2] = blue;
		}
	}
	return stream_upload(scratch, size);
}
#endif

static unsigned long index_upload(const void *data, unsigned long size)
{
	unsigned long offset;
	unsigned long reserved = (size + 15) & ~15UL;

	state_element_array_buffer(device.index_buffer);
	if (device.index_offset + reserved > INDEX_BUFFER_SIZE)
	{
		glBufferData(GL_ELEMENT_ARRAY_BUFFER, INDEX_BUFFER_SIZE, NULL, GL_STREAM_DRAW);
		device.index_offset = 0;
	}
	offset = device.index_offset;
#ifdef HALO_ANDROID
	host_gl_buffer_write(GL_ELEMENT_ARRAY_BUFFER, (unsigned int)offset, (unsigned int)size, data);
#else
	buffer_upload(GL_ELEMENT_ARRAY_BUFFER, offset, size, data);
#endif
	device.index_offset += reserved;
	return offset;
}

static void attribute_format(const struct vertex_element *element, GLint *size, GLenum *type, GLboolean *normalized)
{
	*normalized = GL_FALSE;
	switch (element->type)
	{
	case D3DVSDT_FLOAT1: *size = 1; *type = GL_FLOAT; break;
	case D3DVSDT_FLOAT2: *size = 2; *type = GL_FLOAT; break;
	case D3DVSDT_FLOAT3: case D3DVSDT_FLOAT2H: *size = 3; *type = GL_FLOAT; break;
	case D3DVSDT_FLOAT4: *size = 4; *type = GL_FLOAT; break;
#ifdef HALO_ANDROID
	/* ES has no BGRA attributes: stream_upload_swizzled swaps the bytes */
	case D3DVSDT_D3DCOLOR: *size = 4; *type = GL_UNSIGNED_BYTE; *normalized = GL_TRUE; break;
#else
	case D3DVSDT_D3DCOLOR: *size = GL_BGRA; *type = GL_UNSIGNED_BYTE; *normalized = GL_TRUE; break;
#endif
	case D3DVSDT_SHORT1: *size = 1; *type = GL_SHORT; break;
	case D3DVSDT_SHORT2: *size = 2; *type = GL_SHORT; break;
	case D3DVSDT_SHORT3: *size = 3; *type = GL_SHORT; break;
	case D3DVSDT_SHORT4: *size = 4; *type = GL_SHORT; break;
	case D3DVSDT_NORMSHORT1: *size = 1; *type = GL_SHORT; *normalized = GL_TRUE; break;
	case D3DVSDT_NORMSHORT2: *size = 2; *type = GL_SHORT; *normalized = GL_TRUE; break;
	case D3DVSDT_NORMSHORT3: *size = 3; *type = GL_SHORT; *normalized = GL_TRUE; break;
	case D3DVSDT_NORMSHORT4: *size = 4; *type = GL_SHORT; *normalized = GL_TRUE; break;
	case D3DVSDT_PBYTE1: *size = 1; *type = GL_UNSIGNED_BYTE; *normalized = GL_TRUE; break;
	case D3DVSDT_PBYTE2: *size = 2; *type = GL_UNSIGNED_BYTE; *normalized = GL_TRUE; break;
	case D3DVSDT_PBYTE3: *size = 3; *type = GL_UNSIGNED_BYTE; *normalized = GL_TRUE; break;
	case D3DVSDT_PBYTE4: *size = 4; *type = GL_UNSIGNED_BYTE; *normalized = GL_TRUE; break;
	default: *size = 4; *type = GL_FLOAT; break;
	}
}

/* upload vertices [first, first + count) of every stream the declaration
uses and point the attributes at them; attribute data then starts at
vertex 0 of the uploaded range */
#ifdef HALO_ANDROID
/* ES has no BGRA attributes, so a stream with colours is swizzled as it is
uploaded (stream_upload_swizzled) and cannot come from the mirror */
static BOOL stream_has_colors(const struct vertex_shader_object *declaration, unsigned long stream)
{
	unsigned long index;

	for (index = 0; index < declaration->element_count; index++)
	{
		if (declaration->elements[index].stream == stream && declaration->elements[index].type == D3DVSDT_D3DCOLOR)
			return TRUE;
	}
	return FALSE;
}
#endif

static void setup_streams(unsigned long first, unsigned long count)
{
	struct vertex_shader_object *declaration = device.vertex_shader;
	GLuint stream_buffers[16];
	unsigned long stream_offsets[16];
	BOOL placed[16] = { FALSE };
	BOOL enabled[XGPU_VERTEX_ATTRIBUTE_COUNT] = { FALSE };
	unsigned long index, total = 0;

	/* the mirror first; then one reservation for everything streamed */
	for (index = 0; index < declaration->element_count; index++)
	{
		const struct vertex_element *element = &declaration->elements[index];
		unsigned long stream = element->stream;
		unsigned long stride = device.streams[stream].stride;
		unsigned long bytes = stride ? stride * count : 64;
		unsigned long base;

		if (!device.streams[stream].data || element->type == D3DVSDT_NONE || placed[stream])
			continue;
		placed[stream] = TRUE;
		stream_buffers[stream] = 0;
		base = (unsigned long)PLATFORM_PHYSICAL_TO_VIRTUAL(device.streams[stream].data) + first * stride;
#ifdef HALO_ANDROID
		if (!stream_has_colors(declaration, stream))
#endif
		if (mirror_range(base, bytes, &stream_buffers[stream], &stream_offsets[stream], NULL))
			continue;
		stream_buffers[stream] = 0;
		total += (bytes + 15) & ~15UL;
	}
	stream_reserve(total);
	for (index = 0; index < declaration->element_count; index++)
	{
		const struct vertex_element *element = &declaration->elements[index];
		unsigned long stream = element->stream;
		unsigned long stride = device.streams[stream].stride;
		GLint size;
		GLenum type;
		GLboolean normalized;

		if (!device.streams[stream].data || element->type == D3DVSDT_NONE)
			continue;
		if (!stream_buffers[stream])
		{
			const unsigned char *base = PLATFORM_PHYSICAL_TO_VIRTUAL(device.streams[stream].data);
			unsigned long bytes = stride ? stride * count : 64;

#ifdef HALO_ANDROID
			stream_offsets[stream] = stream_upload_swizzled(declaration, stream, base + first * stride, bytes, stride);
#else
			stream_offsets[stream] = stream_upload(base + first * stride, bytes);
#endif
			stream_buffers[stream] = device.stream_buffer;
			stats.streamed_bytes += bytes;
		}
		if (vertex_bindings_supported)
		{
			/* Bind each stream once; its attributes keep their formats. */
			state_vertex_buffer((GLuint)stream, stream_buffers[stream], stream_offsets[stream], (GLsizei)stride);
			if (element->type == D3DVSDT_NORMPACKED3)
			{
				state_attribute_format(element->reg, (GLuint)stream, 1, GL_UNSIGNED_INT, GL_FALSE, TRUE,
					(GLuint)element->offset);
			}
			else
			{
				attribute_format(element, &size, &type, &normalized);
				state_attribute_format(element->reg, (GLuint)stream, size, type, normalized, FALSE,
					(GLuint)element->offset);
			}
		}
		else
		{
			if (element->type == D3DVSDT_NORMPACKED3)
			{
				state_attribute_pointer(element->reg, stream_buffers[stream], 1, GL_UNSIGNED_INT, GL_FALSE, TRUE,
					(GLsizei)stride, stream_offsets[stream] + element->offset);
			}
			else
			{
				attribute_format(element, &size, &type, &normalized);
				state_attribute_pointer(element->reg, stream_buffers[stream], size, type, normalized, FALSE,
					(GLsizei)stride, stream_offsets[stream] + element->offset);
			}
		}
		enabled[element->reg] = TRUE;
	}
	for (index = 0; index < XGPU_VERTEX_ATTRIBUTE_COUNT; index++)
	{
		if (!enabled[index])
			state_attribute_value(index, declaration->packed_mask & (1UL << index) ? NULL : device.attributes[index]);
	}
}

#ifdef HALO_ANDROID
/* ---------- NVIDIA CPU skeletal vertices

A draw's vertices are cut into chunks, which the render thread and up to
ANDROID_CPU_WORKERS_MAXIMUM worker threads take in turn: a chunk's inputs
are decoded column by column (only the registers the program reads), the
original program runs for each vertex, and the attributes it writes go
straight into their planes of one upload. The workers touch neither GL nor
any state but the job's; only the render thread uploads and binds. Every
vertex gives the same result whichever thread runs it, and a draw is
finished before the next one starts. */

#define ANDROID_CPU_CHUNK 64
/* smaller draws stay on the render thread: waking a worker costs more */
#define ANDROID_CPU_PARALLEL_MINIMUM 192
#define ANDROID_CPU_WORKERS_MAXIMUM 3
/* how long a worker looks for the next draw before it sleeps; a model's
draws follow each other within microseconds, frames come milliseconds
apart */
#define ANDROID_CPU_WORKER_SPINS 20000
/* the attributes of a vertex the GPU reads: nine float4, fog and point size */
#define ANDROID_CPU_VERTEX_BYTES (9 * 4 * sizeof(float) + 2 * sizeof(float))

struct android_cpu_stream
{
	const unsigned char *data;
	unsigned long stride, type, reg;
};

struct android_cpu_job
{
	const struct nv2a_cpu_program *program;
	const float (*constants)[4];
	const float *viewport_scale, *viewport_offset;
	float screen_offset, point_size;
	/* every input register of every vertex (immediate mode), or decoded
	from the streams into the job's own array */
	const float (*inputs)[16][4];
	float (*decoded)[16][4];
	struct android_cpu_stream streams[16];
	unsigned long stream_count;
	/* read registers no stream gives: one value for every vertex */
	float defaults[16][4];
	unsigned default_registers;
	/* attribute a's float4 plane is planes + plane_offset[a] (written
	attributes only); the fog/point size pairs at auxiliary_offset */
	unsigned char *planes;
	unsigned long plane_offset[9], auxiliary_offset;
	unsigned written;
	BOOL auxiliary;
	unsigned long count, chunk_count;
	unsigned long next_chunk, done_chunks;
};

static struct
{
	pthread_mutex_t lock;
	pthread_cond_t wake;
	struct android_cpu_job *job;
	/* a new job was opened (workers look for this), and whether one is
	open; workers inside a job are busy, and the render thread waits for
	them to leave before the job's memory is used again */
	unsigned int generation, open, busy, sleepers;
	unsigned long workers;
	BOOL started;
} android_cpu_pool = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER };

static inline void android_cpu_relax(void)
{
#if defined(__aarch64__) || defined(__arm64__)
	__asm__ __volatile__("yield" ::: "memory");
#else
	__asm__ __volatile__("" ::: "memory");
#endif
}

static void android_cpu_chunk(struct android_cpu_job *job, unsigned long chunk)
{
	unsigned long first = chunk * ANDROID_CPU_CHUNK;
	unsigned long count = job->count - first < ANDROID_CPU_CHUNK ? job->count - first : ANDROID_CPU_CHUNK;
	const float (*inputs)[16][4] = job->inputs;
	unsigned long vertex, index;
	unsigned reg;

	if (!inputs)
	{
		float (*decoded)[16][4] = job->decoded + first;

		for (reg = 0; reg < 16; reg++)
		{
			if (job->default_registers & (1U << reg))
			{
				for (vertex = 0; vertex < count; vertex++)
					memcpy(decoded[vertex][reg], job->defaults[reg], sizeof(job->defaults[reg]));
			}
		}
		for (index = 0; index < job->stream_count; index++)
		{
			const struct android_cpu_stream *stream = &job->streams[index];

			nv2a_cpu_attribute_decode_column(stream->type, stream->data + first * stream->stride,
				stream->stride, count, decoded, (unsigned)stream->reg);
		}
		inputs = (const float (*)[16][4])job->decoded;
	}
	for (vertex = first; vertex < first + count; vertex++)
	{
		struct nv2a_cpu_vertex result;

		nv2a_cpu_vertex_execute(job->program, inputs[vertex], job->constants, job->viewport_scale,
			job->viewport_offset, job->screen_offset, job->point_size, &result);
		for (index = 0; index < 9; index++)
		{
			if (job->written & (1U << index))
				memcpy(job->planes + job->plane_offset[index] + vertex * 4 * sizeof(float), result.value[index],
					4 * sizeof(float));
		}
		if (job->auxiliary)
			memcpy(job->planes + job->auxiliary_offset + vertex * 2 * sizeof(float), &result.fog, 2 * sizeof(float));
	}
}

static void android_cpu_job_work(struct android_cpu_job *job)
{
	for (;;)
	{
		unsigned long chunk = __atomic_fetch_add(&job->next_chunk, 1, __ATOMIC_SEQ_CST);

		if (chunk >= job->chunk_count)
			return;
		android_cpu_chunk(job, chunk);
		__atomic_fetch_add(&job->done_chunks, 1, __ATOMIC_RELEASE);
	}
}

static void *android_cpu_worker(void *unused)
{
	unsigned int seen = __atomic_load_n(&android_cpu_pool.generation, __ATOMIC_SEQ_CST);

	(void)unused;
	for (;;)
	{
		unsigned int generation = seen;
		unsigned long spins;

		for (spins = 0; spins < ANDROID_CPU_WORKER_SPINS; spins++)
		{
			generation = __atomic_load_n(&android_cpu_pool.generation, __ATOMIC_SEQ_CST);
			if (generation != seen)
				break;
			android_cpu_relax();
		}
		if (generation == seen)
		{
			pthread_mutex_lock(&android_cpu_pool.lock);
			__atomic_add_fetch(&android_cpu_pool.sleepers, 1, __ATOMIC_SEQ_CST);
			while ((generation = __atomic_load_n(&android_cpu_pool.generation, __ATOMIC_SEQ_CST)) == seen)
				pthread_cond_wait(&android_cpu_pool.wake, &android_cpu_pool.lock);
			__atomic_sub_fetch(&android_cpu_pool.sleepers, 1, __ATOMIC_SEQ_CST);
			pthread_mutex_unlock(&android_cpu_pool.lock);
		}
		seen = generation;
		/* enter, then check the job is still open: the render thread closes
		it, then waits for every worker inside to leave */
		__atomic_add_fetch(&android_cpu_pool.busy, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&android_cpu_pool.open, __ATOMIC_SEQ_CST))
			android_cpu_job_work(android_cpu_pool.job);
		__atomic_sub_fetch(&android_cpu_pool.busy, 1, __ATOMIC_SEQ_CST);
	}
	return NULL;
}

/* the workers, started once: two fewer than the processors (the render
thread and the GL driver's own), at least one */
static unsigned long android_cpu_workers(void)
{
	if (!android_cpu_pool.started)
	{
		long processors = sysconf(_SC_NPROCESSORS_ONLN);
		unsigned long wanted = processors > 3 ? (unsigned long)processors - 2 : 1, index;

		android_cpu_pool.started = TRUE;
		if (wanted > ANDROID_CPU_WORKERS_MAXIMUM)
			wanted = ANDROID_CPU_WORKERS_MAXIMUM;
		for (index = 0; index < wanted; index++)
		{
			pthread_t thread;

			if (pthread_create(&thread, NULL, android_cpu_worker, NULL) != 0)
				break;
			pthread_detach(thread);
			android_cpu_pool.workers++;
		}
		platform_log("NVIDIA CPU skeletal workers: %lu of %lu started (%ld processors online)",
			android_cpu_pool.workers, wanted, processors);
	}
	return android_cpu_pool.workers;
}

static void android_cpu_job_run(struct android_cpu_job *job, BOOL parallel)
{
	job->next_chunk = 0;
	job->done_chunks = 0;
	if (!parallel)
	{
		android_cpu_job_work(job);
		return;
	}
	android_cpu_pool.job = job;
	__atomic_store_n(&android_cpu_pool.open, 1, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&android_cpu_pool.generation, 1, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&android_cpu_pool.sleepers, __ATOMIC_SEQ_CST))
	{
		pthread_mutex_lock(&android_cpu_pool.lock);
		pthread_cond_broadcast(&android_cpu_pool.wake);
		pthread_mutex_unlock(&android_cpu_pool.lock);
	}
	android_cpu_job_work(job);
	while (__atomic_load_n(&job->done_chunks, __ATOMIC_ACQUIRE) < job->chunk_count)
		android_cpu_relax();
	__atomic_store_n(&android_cpu_pool.open, 0, __ATOMIC_SEQ_CST);
	while (__atomic_load_n(&android_cpu_pool.busy, __ATOMIC_SEQ_CST))
		android_cpu_relax();
}

static BOOL android_cpu_setup_vertices(unsigned long first, unsigned long count, const float *immediate)
{
	static struct android_cpu_job job;
	static float (*decoded)[16][4];
	static unsigned long decoded_capacity;
	static unsigned char *planes;
	static unsigned long planes_capacity;
	static const float initial[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	struct vertex_shader_object *declaration = device.vertex_shader;
	const struct nv2a_cpu_program *program = android_active_cpu_program;
	unsigned inputs = nv2a_cpu_program_inputs(program), outputs = nv2a_cpu_program_outputs(program);
	unsigned long index, offset, bytes, stream_registers = 0, planes_written = 0;
	BOOL parallel;

	if (count > STREAM_BUFFER_SIZE / ANDROID_CPU_VERTEX_BYTES)
	{
		platform_log("NVIDIA CPU skeletal draw rejected: %lu vertices exceed the streaming buffer", count);
		return FALSE;
	}
	bytes = count * ANDROID_CPU_VERTEX_BYTES;
	if (bytes > planes_capacity)
	{
		unsigned char *larger = realloc(planes, bytes);

		if (!larger)
		{
			platform_log("NVIDIA CPU skeletal upload allocation failed (%lu bytes)", bytes);
			return FALSE;
		}
		planes = larger;
		planes_capacity = bytes;
	}
	if (!immediate && count > decoded_capacity)
	{
		void *larger = realloc(decoded, count * sizeof(*decoded));

		if (!larger)
		{
			platform_log("NVIDIA CPU skeletal input allocation failed (%lu vertices)", count);
			return FALSE;
		}
		decoded = larger;
		decoded_capacity = count;
	}

	job.program = program;
	job.constants = (const float (*)[4])device.constants;
	job.viewport_scale = draw_uniforms.viewport_scale;
	job.viewport_offset = draw_uniforms.viewport_offset;
	job.screen_offset = draw_uniforms.screen_offset;
	job.point_size = draw_uniforms.point_size;
	job.inputs = (const float (*)[16][4])immediate;
	job.decoded = decoded;
	job.stream_count = 0;
	job.count = count;
	job.chunk_count = (count + ANDROID_CPU_CHUNK - 1) / ANDROID_CPU_CHUNK;
	if (!immediate)
	{
		/* Resolve addresses and constant streams once per draw. Only the last
		valid element for a register matters, as in the original element loop. */
		const struct vertex_element *last[16] = { NULL };

		memcpy(job.defaults, device.attributes, sizeof(job.defaults));
		for (index = 0; index < 16; index++)
		{
			if (declaration->packed_mask & (1UL << index))
			{
				job.defaults[index][0] = job.defaults[index][1] = job.defaults[index][2] = 0.0f;
				job.defaults[index][3] = 1.0f;
			}
		}
		for (index = 0; index < declaration->element_count; index++)
		{
			const struct vertex_element *element = &declaration->elements[index];

			if (element->type != D3DVSDT_NONE && device.streams[element->stream].data)
				last[element->reg] = element;
		}
		for (index = 0; index < 16; index++)
		{
			const struct vertex_element *element = last[index];
			const unsigned char *base;
			unsigned long stride;

			if (!element || !(inputs & (1U << index)))
				continue;
			stride = device.streams[element->stream].stride;
			base = PLATFORM_PHYSICAL_TO_VIRTUAL(device.streams[element->stream].data);
			base += first * stride + element->offset;
			if (!stride)
			{
				nv2a_cpu_attribute_decode(element->type, base, job.defaults[index]);
			}
			else
			{
				job.streams[job.stream_count].data = base;
				job.streams[job.stream_count].stride = stride;
				job.streams[job.stream_count].type = element->type;
				job.streams[job.stream_count++].reg = index;
				stream_registers |= 1UL << index;
			}
		}
		job.default_registers = inputs & ~(unsigned)stream_registers;
	}
	/* the planes of the attributes the program writes, one after another */
	job.written = outputs & 0x1ffU;
	for (index = 0; index < 9; index++)
	{
		if (job.written & (1U << index))
			job.plane_offset[index] = planes_written++ * count * 4 * sizeof(float);
	}
	job.auxiliary = (outputs & (NV2A_CPU_OUTPUT_FOG | NV2A_CPU_OUTPUT_POINT_SIZE)) != 0;
	job.auxiliary_offset = planes_written * count * 4 * sizeof(float);
	job.planes = planes;
	bytes = job.auxiliary_offset + (job.auxiliary ? count * 2 * sizeof(float) : 0);
	nv2a_cpu_program_prepare_constants(android_active_cpu_program, device.constants);
	parallel = count >= ANDROID_CPU_PARALLEL_MINIMUM && android_cpu_workers() > 0;
	android_cpu_job_run(&job, parallel);

	/* One reservation/upload: orphaning cannot invalidate a second stream.
	The existing ring and index rebasing still govern this draw. Attributes
	the program never writes read their constant value instead. */
	offset = stream_upload(planes, bytes);
	stats.streamed_bytes += bytes;
	for (index = 0; index < 9; index++)
	{
		if (job.written & (1U << index))
			state_attribute_pointer((GLuint)index, device.stream_buffer, 4, GL_FLOAT, GL_FALSE, FALSE,
				4 * sizeof(float), offset + job.plane_offset[index]);
		else
			state_attribute_value((GLuint)index, initial);
	}
	if (job.auxiliary)
	{
		state_attribute_pointer(9, device.stream_buffer, 2, GL_FLOAT, GL_FALSE, FALSE,
			2 * sizeof(float), offset + job.auxiliary_offset);
	}
	else
	{
		const float auxiliary[4] = { 1.0f, draw_uniforms.point_size, 0.0f, 1.0f };

		state_attribute_value(9, auxiliary);
	}
	for (index = 10; index < 16; index++) state_attribute_value(index, device.attributes[index]);
	return TRUE;
}
#endif

static GLenum primitive_mode(D3DPRIMITIVETYPE type)
{
	switch (type)
	{
	case D3DPT_POINTLIST: return GL_POINTS;
	case D3DPT_LINELIST: return GL_LINES;
	case D3DPT_LINELOOP: return GL_LINE_LOOP;
	case D3DPT_LINESTRIP: return GL_LINE_STRIP;
	case D3DPT_TRIANGLESTRIP:
	case D3DPT_QUADSTRIP: return GL_TRIANGLE_STRIP;
	case D3DPT_TRIANGLEFAN:
	case D3DPT_POLYGON: return GL_TRIANGLE_FAN;
	default: return GL_TRIANGLES;
	}
}

/* quads become two triangles each */
static WORD *quad_indices(const WORD *indices, unsigned long count, unsigned long *out_count)
{
	unsigned long quads = count / 4;
	WORD *result = malloc(quads * 6 * sizeof(WORD) + 2);
	unsigned long quad;

	for (quad = 0; quad < quads; quad++)
	{
		WORD v0 = indices ? indices[quad * 4] : (WORD)(quad * 4);
		WORD v1 = indices ? indices[quad * 4 + 1] : (WORD)(quad * 4 + 1);
		WORD v2 = indices ? indices[quad * 4 + 2] : (WORD)(quad * 4 + 2);
		WORD v3 = indices ? indices[quad * 4 + 3] : (WORD)(quad * 4 + 3);

		result[quad * 6 + 0] = v0;
		result[quad * 6 + 1] = v1;
		result[quad * 6 + 2] = v2;
		result[quad * 6 + 3] = v0;
		result[quad * 6 + 4] = v2;
		result[quad * 6 + 5] = v3;
	}
	*out_count = quads * 6;
	return result;
}

void WINAPI D3DDevice_SetStreamSource(UINT stream_number, D3DVertexBuffer *stream_data, UINT stride)
{
	if (stream_number >= 16)
		return;
	device.streams[stream_number].data = stream_data ? stream_data->Data : 0;
	device.streams[stream_number].stride = stride;
}

void WINAPI D3DDevice_SetIndices(D3DIndexBuffer *index_data, UINT base_vertex_index)
{
	device.base_vertex_index = base_vertex_index;
	/* an index buffer's Data is a window address, not an offset within one:
	from a map file it is the address the window was linked at, and from
	CreateIndexBuffer ordinary memory, which the move leaves alone */
	D3D__IndexData = index_data ? (WORD *)PORT_WINDOW_REBASE(index_data->Data) : NULL;
}

void WINAPI D3DDevice_DrawVertices(D3DPRIMITIVETYPE primitive_type, UINT start_vertex, UINT vertex_count)
{
	if (!vertex_count || !prepare_draw(FALSE))
		return;
	trace_draw("draw", primitive_type, vertex_count, NULL);
#ifdef HALO_ANDROID
	if (android_active_cpu_program)
	{
		if (!android_cpu_setup_vertices(start_vertex, vertex_count, NULL)) return;
	}
	else
#endif
		setup_streams(start_vertex, vertex_count);
	if (primitive_type == D3DPT_QUADLIST)
	{
		unsigned long count;
		WORD *indices = quad_indices(NULL, vertex_count, &count);

		glDrawElements(GL_TRIANGLES, (GLsizei)count, GL_UNSIGNED_SHORT,
			(const void *)index_upload(indices, count * sizeof(WORD)));
		free(indices);
	}
	else
	{
		glDrawArrays(primitive_mode(primitive_type), 0, (GLsizei)vertex_count);
	}
	gl_check_errors("draw");
}

void WINAPI D3DDevice_DrawIndexedVertices(D3DPRIMITIVETYPE primitive_type, UINT vertex_count, CONST WORD *index_data)
{
	unsigned long minimum, maximum, index, count, generation = 0, index_offset = 0;
	WORD *indices = NULL;
	const WORD *source = index_data;
	GLuint index_buffer = 0;
	BOOL mirrored;

	if (!vertex_count || !index_data || !prepare_draw(FALSE))
		return;
	/* quads are drawn as triangles, from indices made for the draw */
	mirrored = primitive_type != D3DPT_QUADLIST &&
#ifdef HALO_ANDROID
		xgpu_capabilities.base_vertex &&
#endif
		mirror_range((unsigned long)index_data, vertex_count * sizeof(WORD), &index_buffer, &index_offset, &generation);
	index_extent(index_data, vertex_count, generation, mirrored, &minimum, &maximum);
	trace_draw("indexed", primitive_type, vertex_count, NULL);
	/* (the streams from the base vertex on: index i is vertex base + i) */
#ifdef HALO_ANDROID
	if (android_active_cpu_program)
	{
		if (!android_cpu_setup_vertices(device.base_vertex_index + minimum, maximum - minimum + 1, NULL)) return;
	}
	else
#endif
		setup_streams(device.base_vertex_index + minimum, maximum - minimum + 1);
	if (mirrored)
	{
		/* the attributes start at vertex minimum */
		state_element_array_buffer(index_buffer);
		glDrawElementsBaseVertex(primitive_mode(primitive_type), (GLsizei)vertex_count, GL_UNSIGNED_SHORT,
			(const void *)index_offset, -(GLint)minimum);
		return;
	}
	stats.streamed_bytes += vertex_count * sizeof(WORD);
	count = vertex_count;
	if (primitive_type == D3DPT_QUADLIST)
	{
		indices = quad_indices(index_data, vertex_count, &count);
		source = indices;
	}
#ifdef HALO_ANDROID
	if (!xgpu_capabilities.base_vertex)
	{
		/* the indices are copied anyway: rebase them */
		WORD *rebased = malloc(count * sizeof(WORD) + 2);

		for (index = 0; index < count; index++)
			rebased[index] = (WORD)(source[index] - minimum);
		glDrawElements(primitive_mode(primitive_type), (GLsizei)count, GL_UNSIGNED_SHORT,
			(const void *)index_upload(rebased, count * sizeof(WORD)));
		free(rebased);
		free(indices);
		return;
	}
#endif
	(void)index;
	glDrawElementsBaseVertex(primitive_mode(primitive_type), (GLsizei)count, GL_UNSIGNED_SHORT,
		(const void *)index_upload(source, count * sizeof(WORD)), -(GLint)minimum);
	free(indices);
}

/* ---------- immediate mode */

void WINAPI D3DDevice_Begin(D3DPRIMITIVETYPE primitive_type)
{
	device.immediate_active = TRUE;
	device.immediate_type = primitive_type;
	device.immediate_count = 0;
}

static void immediate_emit(void)
{
	unsigned long floats = XGPU_VERTEX_ATTRIBUTE_COUNT * 4;

	if (device.immediate_count == device.immediate_capacity)
	{
		device.immediate_capacity = device.immediate_capacity ? device.immediate_capacity * 2 : 256;
		device.immediate_vertices = realloc(device.immediate_vertices,
			device.immediate_capacity * floats * sizeof(float));
	}
	memcpy(device.immediate_vertices + device.immediate_count * floats, device.attributes, floats * sizeof(float));
	device.immediate_count++;
}

void WINAPI D3DDevice_End(void)
{
	unsigned long stride = XGPU_VERTEX_ATTRIBUTE_COUNT * 4 * sizeof(float);
	unsigned long offset, index, count = device.immediate_count;
	D3DPRIMITIVETYPE type = device.immediate_type;

	device.immediate_active = FALSE;
	if (!count || !prepare_draw(TRUE))
		return;
	trace_draw("immediate", type, count, device.immediate_vertices);
#ifdef HALO_ANDROID
	if (android_active_cpu_program)
	{
		if (!android_cpu_setup_vertices(0, count, device.immediate_vertices)) return;
	}
	else
#endif
	{
		offset = stream_upload(device.immediate_vertices, count * stride);
		if (vertex_bindings_supported)
		{
			/* Every attribute reads four floats from binding 0. */
			state_vertex_buffer(0, device.stream_buffer, offset, (GLsizei)stride);
			for (index = 0; index < XGPU_VERTEX_ATTRIBUTE_COUNT; index++)
				state_attribute_format(index, 0, 4, GL_FLOAT, GL_FALSE, FALSE, (GLuint)(index * 4 * sizeof(float)));
		}
		else
		{
			for (index = 0; index < XGPU_VERTEX_ATTRIBUTE_COUNT; index++)
			{
				state_attribute_pointer(index, device.stream_buffer, 4, GL_FLOAT, GL_FALSE, FALSE, (GLsizei)stride,
					offset + index * 4 * sizeof(float));
			}
		}
	}
	if (type == D3DPT_QUADLIST)
	{
		unsigned long index_count;
		WORD *indices = quad_indices(NULL, count, &index_count);

		glDrawElements(GL_TRIANGLES, (GLsizei)index_count, GL_UNSIGNED_SHORT,
			(const void *)index_upload(indices, index_count * sizeof(WORD)));
		free(indices);
	}
	else
	{
		glDrawArrays(primitive_mode(type), 0, (GLsizei)count);
	}
	gl_check_errors("immediate draw");
}

static void set_attribute(INT reg, float a, float b, float c, float d)
{
	BOOL emit = FALSE;

	if (reg == D3DVSDE_VERTEX)
	{
		reg = 0;
		emit = TRUE;
	}
	if (reg < 0 || reg >= XGPU_VERTEX_ATTRIBUTE_COUNT)
		return;
	device.attributes[reg][0] = a;
	device.attributes[reg][1] = b;
	device.attributes[reg][2] = c;
	device.attributes[reg][3] = d;
	/* like the hardware, writing register 0 completes a vertex */
	if (device.immediate_active && (emit || reg == 0))
		immediate_emit();
}

void WINAPI D3DDevice_SetVertexData2f(INT reg, FLOAT a, FLOAT b)
{
	set_attribute(reg, a, b, 0.0f, 1.0f);
}

void WINAPI D3DDevice_SetVertexData4f(INT reg, FLOAT a, FLOAT b, FLOAT c, FLOAT d)
{
	set_attribute(reg, a, b, c, d);
}

void WINAPI D3DDevice_SetVertexData2s(INT reg, SHORT a, SHORT b)
{
	set_attribute(reg, (float)a, (float)b, 0.0f, 1.0f);
}

void WINAPI D3DDevice_SetVertexData4ub(INT reg, BYTE a, BYTE b, BYTE c, BYTE d)
{
	set_attribute(reg, a / 255.0f, b / 255.0f, c / 255.0f, d / 255.0f);
}

void WINAPI D3DDevice_SetVertexDataColor(INT reg, D3DCOLOR color)
{
	float value[4];

	color_to_vec4(color, value);
	set_attribute(reg, value[0], value[1], value[2], value[3]);
}

/* ---------- clearing */

void WINAPI D3DDevice_Clear(DWORD count, CONST D3DRECT *rectangles, DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
	float rgba[4];
	GLbitfield mask = 0;
	BOOL has_depth = FALSE;
	DWORD index;

	if (!device.gl_ready || !bind_targets(&has_depth))
		return;
	if (trace_frame())
		platform_log("clear flags %lx color %08lx z %g count %lu target %08lx depth %08lx", (unsigned long)flags,
			(unsigned long)color, z, (unsigned long)count,
			device.render_target ? (unsigned long)device.render_target->Data : 0,
			device.depth_stencil ? (unsigned long)device.depth_stencil->Data : 0);
	stats.clears++;
	color_to_vec4(color, rgba);
	if (flags & D3DCLEAR_TARGET)
	{
		/* the Xbox clears the channels named (D3DCLEAR_TARGET_R, _G, _B, _A):
		the fog screen clears only alpha, leaving the picture under the fog */
		glColorMask((flags & D3DCLEAR_TARGET_R) != 0, (flags & D3DCLEAR_TARGET_G) != 0,
			(flags & D3DCLEAR_TARGET_B) != 0, (flags & D3DCLEAR_TARGET_A) != 0);
		glClearColor(rgba[0], rgba[1], rgba[2], rgba[3]);
		mask |= GL_COLOR_BUFFER_BIT;
	}
	if (has_depth && (flags & D3DCLEAR_ZBUFFER))
	{
		glDepthMask(GL_TRUE);
		glClearDepth(z);
		mask |= GL_DEPTH_BUFFER_BIT;
	}
	if (has_depth && (flags & D3DCLEAR_STENCIL))
	{
		glStencilMask(0xff);
		glClearStencil((GLint)stencil);
		mask |= GL_STENCIL_BUFFER_BIT;
	}
	if (!mask)
		return;
	if (!count || !rectangles)
	{
		/* the NV2A clips a viewport-less clear to the viewport, which is what
		keeps a split-screen window's clear from wiping the other window */
		GLint x0 = target_pixel((float)device.viewport.X, 0);
		GLint y0 = target_pixel((float)device.viewport.Y, 1);

		glEnable(GL_SCISSOR_TEST);
		glScissor(x0, y0, target_pixel((float)(device.viewport.X + device.viewport.Width), 0) - x0,
			target_pixel((float)(device.viewport.Y + device.viewport.Height), 1) - y0);
		glClear(mask);
		glDisable(GL_SCISSOR_TEST);
		xgpu_gl_state_invalidate();
		return;
	}
	glEnable(GL_SCISSOR_TEST);
	for (index = 0; index < count; index++)
	{
		INT left = rectangles[index].x1 > device.viewport.X ? rectangles[index].x1 : device.viewport.X;
		INT top = rectangles[index].y1 > device.viewport.Y ? rectangles[index].y1 : device.viewport.Y;
		INT right = rectangles[index].x2 < device.viewport.X + device.viewport.Width ?
			rectangles[index].x2 : device.viewport.X + device.viewport.Width;
		INT bottom = rectangles[index].y2 < device.viewport.Y + device.viewport.Height ?
			rectangles[index].y2 : device.viewport.Y + device.viewport.Height;
		GLint x0, y0;

		if (left >= right || top >= bottom)
			continue;
		x0 = target_pixel((float)(left + UI_OFFSET), 0);
		y0 = target_pixel((float)top, 1);
		glScissor(x0, y0, target_pixel((float)(right + UI_OFFSET), 0) - x0,
			target_pixel((float)bottom, 1) - y0);
		glClear(mask);
	}
	glDisable(GL_SCISSOR_TEST);
	xgpu_gl_state_invalidate();
}

/* ---------- presentation */

static void write_screenshot(struct render_target_entry *target)
{
	const char *directory = *config_string("debug.screenshot_directory") ?
		config_string("debug.screenshot_directory") : NULL;
	unsigned long width = target->target.gl_width, height = target->target.gl_height;
	unsigned char *pixels;
	char path[512];
	FILE *file;
	unsigned long row;
	unsigned char header[54] = { 'B', 'M' };
	unsigned long image_size = width * height * 4;

	if (!directory)
		return;
	pixels = malloc(image_size);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer_get(target->target.texture, 0));
	glReadPixels(0, 0, (GLsizei)width, (GLsizei)height, GL_BGRA, GL_UNSIGNED_BYTE, pixels);
	/* the display ignores destination alpha, which the game uses as scratch;
	image viewers would show it as transparency */
	for (row = 0; row < width * height; row++)
	{
#ifdef HALO_ANDROID
		unsigned char red = pixels[row * 4];

		pixels[row * 4] = pixels[row * 4 + 2];
		pixels[row * 4 + 2] = red;
#endif
		pixels[row * 4 + 3] = 0xff;
	}
	snprintf(path, sizeof(path), "%s/frame%05lu.bmp", directory, device.frame);
	file = fopen(path, "wb");
	if (file)
	{
		*(unsigned int *)(header + 2) = (unsigned int)(54 + image_size);
		*(unsigned int *)(header + 10) = 54;
		*(unsigned int *)(header + 14) = 40;
		*(int *)(header + 18) = (int)width;
		*(int *)(header + 22) = -(int)height; /* rows from the top, as read */
		*(unsigned short *)(header + 26) = 1;
		*(unsigned short *)(header + 28) = 32;
		*(unsigned int *)(header + 34) = (unsigned int)image_size;
		fwrite(header, 1, sizeof(header), file);
		for (row = 0; row < height; row++)
			fwrite(pixels + row * width * 4, 1, width * 4, file);
		fclose(file);
	}
	free(pixels);
}

void WINAPI D3DDevice_Present(CONST RECT *source_rectangle, CONST RECT *destination_rectangle,
	void *unused, void *unused2)
{
	static long screenshot_every = -1;

	(void)source_rectangle;
	(void)destination_rectangle;
	(void)unused;
	(void)unused2;
#ifdef HALO_ANDROID
	frame_profile.present_entry = hitch_now();
#endif
	if (screenshot_every < 0)
		screenshot_every = config_integer("debug.screenshot_every");

	/* the back buffer's memory comes out of the window. If the window could
	not give it, there is nothing to draw into and every line below would
	fault on it, so the frame is counted and presented without drawing */
	struct render_target_entry *back_buffer =
		device.gl_ready ? render_target_get(&device.back_buffer) : NULL;
	int window_width, window_height, width, height, x, y;

	if (back_buffer)
	{
		if (trace_frame())
			platform_log("present back buffer %08lx texture %u", (unsigned long)device.back_buffer.Data,
				back_buffer->target.texture);
#ifdef HALO_ANDROID
		/* the menu's MSAA: the frame's samples into the texture shown */
		msaa_resolve(back_buffer);
		/* the menu's FPS display: one picture more, at this size */
		host_settings_picture((int)back_buffer->target.gl_width, (int)back_buffer->target.gl_height);
#endif
		if (screenshot_every > 0 && device.frame % (unsigned long)screenshot_every == 0)
			write_screenshot(back_buffer);

		platform_video_drawable_size(&window_width, &window_height);
#ifdef HALO_ANDROID
		/* Fill the actual app surface, including AAOS surfaces whose aspect
		   differs from the physical display used when the game started. */
		width = window_width;
		height = window_height;
		x = y = 0;
#else
		/* letterbox to the back buffer's aspect ratio */
		width = window_width;
		height = (int)((long)window_width * back_buffer->target.gl_height / back_buffer->target.gl_width);
		if (height > window_height)
		{
			height = window_height;
			width = (int)((long)window_height * back_buffer->target.gl_width / back_buffer->target.gl_height);
		}
		x = (window_width - width) / 2;
		y = (window_height - height) / 2;
#endif
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
		glDisable(GL_SCISSOR_TEST);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer_get(back_buffer->target.texture, 0));
		/* Creating the source framebuffer binds both targets. A cached
		map can reach this first blit without a loading-screen draw. */
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
		/* row 0 of the render target is the top of the picture */
#ifdef HALO_ANDROID
        { extern int host_settings_present(unsigned int texture,int src_w,int src_h,int width,int height);
          if (!host_settings_present(back_buffer->target.texture,(int)back_buffer->target.gl_width,
                (int)back_buffer->target.gl_height,width,height))
#endif
		glBlitFramebuffer(0, 0, (GLint)back_buffer->target.gl_width, (GLint)back_buffer->target.gl_height,
			x, y + height, x + width, y, GL_COLOR_BUFFER_BIT, GL_LINEAR);
#ifdef HALO_ANDROID
        }
#endif
#ifdef HALO_ANDROID
		{
			double swap_start = hitch_now();

			platform_video_swap();
			frame_profile.swap_ms = hitch_now() - swap_start;
		}
#else
		platform_video_swap();
#endif
		xgpu_gl_state_invalidate();
		xgpu_texture_cache_begin_frame();
#ifdef HALO_ANDROID
		host_gl_fence_frame((unsigned int)device.buffer_ring);
		device.buffer_ring = (device.buffer_ring + 1) % STREAM_BUFFER_RING;
		{
			double wait_start = hitch_now();

			host_gl_wait_frame((unsigned int)device.buffer_ring);
			frame_profile.gpu_wait_ms = hitch_now() - wait_start;
		}
		if (device.visibility_deferred)
			visibility_deferred_read(device.buffer_ring);
		device.stream_buffer = device.stream_buffers[device.buffer_ring];
		device.index_buffer = device.index_buffers[device.buffer_ring];
		device.stream_offset = 0;
		device.index_offset = 0;
#else
		device.stream_offset = STREAM_BUFFER_SIZE; /* orphan next frame */
		device.index_offset = INDEX_BUFFER_SIZE;
#endif
	}
	device.frame++;
	stats.presents++;
#ifdef HALO_ANDROID
	hitch_frame();
#endif
	if (debug_settings.statistics && device.frame % 60 == 0)
	{
		platform_log("frame %lu: %lu draws, %lu immediate, %lu clears, %lu target changes; skipped %lu no program, %lu no target, %lu link; "
			"%lu KB mirrored, %lu KB streamed",
			device.frame, stats.draws / stats.presents, stats.immediate_draws / stats.presents, stats.clears / stats.presents,
			stats.target_changes / stats.presents, stats.skipped_no_program, stats.skipped_no_target, stats.skipped_link,
			stats.mirrored_bytes / stats.presents / 1024, stats.streamed_bytes / stats.presents / 1024);
		memset(&stats, 0, sizeof(stats));
	}
	platform_pump_events();

#ifdef HALO_ANDROID
	frame_profile.pacing_ms = hitch_now();
#endif
	pthread_mutex_lock(&vertical_blank_lock);
	/* the Xbox keeps at most two frames queued behind its 60 Hz display;
	with interpolation, frames come at the real display's rate instead,
	paced by vsync (platform_video_swap) */
	if (halo_interpolation_enabled())
	{
		flip_count++;
	}
	else
	{
		while (pending_flips >= 2)
			pthread_cond_wait(&vertical_blank_condition, &vertical_blank_lock);
		pending_flips++;
	}
	pthread_mutex_unlock(&vertical_blank_lock);
#ifdef HALO_ANDROID
	frame_profile.previous_exit = hitch_now();
	frame_profile.pacing_ms = frame_profile.previous_exit - frame_profile.pacing_ms;
#endif
}

HRESULT WINAPI D3DDevice_PersistDisplay(void)
{
	return S_OK;
}

#ifdef HALO_ANDROID
/* ---------- the in-game menu's depth of field

render_window calls xgpu_post_process after the world, its effects and
fog, before the lens flares, the HUD and the menus, which therefore stay
sharp. An autofocus: the distance at the crosshair (nine samples around
the screen's middle), followed over some frames, is in focus; what lies
far behind it is blurred the more, the farther it is, never what is in
front of it. The first-person weapon (bit 0 of the stencil, which the game
writes with it: rasterizer_set_stencil_mode) is neither blurred nor blurred
into the world.

The passes: the screen's color, depth and stencil are copied; the copy's
alpha is cleared to 1 and set to 0 where the weapon is; the focus moves
toward the new distance in one of two 1x1 textures (ping-pong, 16 bits in
red and green); the world where the weapon is not is drawn again from the
copy, each pixel gathering twelve taps within its blur. */
#define DOF_LOW_LOG2 (-6.64f)
#define DOF_RANGE_LOG2 18.64f
/* in world units (a tenth of a Halo unit is a foot), at the menu's 100 %:
sharp up to 1.3 times the focus and 1.5 more, fully blurred at twice that
and 6 more (dof_blur); the widest blur a hundredth of the screen's height
and a tenth more. The menu's strength s (0.1 to 2) widens the blur s times
and brings where it starts and where it is full nearer by 1/s */
#define DOF_RADIUS 0.011f
/* the menu's Static depth of field (wish of the project owner, 28.11.2026, as
CubeEvil4's): no autofocus, a fixed focus a world unit and a half ahead, so
the near stays sharp and the distance is always soft (at 50 %: from about 5
units on, full at 23) */
#define DOF_STATIC_FOCUS 1.5f

static struct
{
	BOOL failed, ready;
	GLuint vertex_array;
	GLuint mask_program, focus_program, blur_program, fxaa_program;
	GLint focus_clip, focus_rate, blur_clip, blur_radius, blur_strength, blur_fixed_focus, fxaa_texel;
	GLuint color, depth, framebuffer;
	GLuint focus[2], focus_framebuffer[2];
	int focus_current;
	GLsizei width, height;
	unsigned long last_frame;
} dof;

static const char dof_vertex[] =
	"out vec2 uv;\n"
	"void main()\n"
	"{\n"
	"\tvec2 corner = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
	"\tuv = corner;\n"
	"\tgl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);\n"
	"}\n";

static const char dof_common[] =
	"precision highp float;\n"
	"in vec2 uv;\n"
	"out vec4 result;\n"
	"uniform vec2 clip;\n"
	"uniform highp sampler2D color_texture;\n"
	"uniform highp sampler2D depth_texture;\n"
	"uniform highp sampler2D focus_texture;\n"
	"float linear_depth(float d)\n"
	"{\n"
	"\treturn clip.x * clip.y / max(clip.y - d * (clip.y - clip.x), 1e-6);\n"
	"}\n";

static const char dof_mask[] =
	"void main()\n"
	"{\n"
	"\tresult = vec4(0.0);\n"
	"}\n";

static const char dof_focus[] =
	"uniform float rate;\n"
	"void main()\n"
	"{\n"
	"\tfloat sum = 0.0, weight = 0.0;\n"
	"\tfor (int y = -1; y <= 1; y++)\n"
	"\t\tfor (int x = -1; x <= 1; x++)\n"
	"\t\t{\n"
	"\t\t\tvec2 at = vec2(0.5) + vec2(float(x) * 0.025, float(y) * 0.04);\n"
	"\t\t\tfloat world = texture(color_texture, at).a;\n"
	"\t\t\tsum += log2(max(linear_depth(texture(depth_texture, at).r), 0.01)) * world;\n"
	"\t\t\tweight += world;\n"
	"\t\t}\n"
	"\tvec4 previous = texture(focus_texture, vec2(0.5));\n"
	"\tfloat old = previous.r + previous.g / 255.0;\n"
	"\tfloat now = weight > 0.0 ? clamp((sum / weight - (%.4f)) / %.4f, 0.0, 0.999) : old;\n"
	"\tfloat value = previous.a < 0.5 ? now : mix(old, now, rate);\n"
	"\tfloat high = floor(value * 255.0) / 255.0;\n"
	"\tresult = vec4(high, (value - high) * 255.0, 0.0, 1.0);\n"
	"}\n";

static const char dof_blur[] =
	"uniform vec2 radius;\n"
	"uniform float strength;\n"
	"uniform float fixed_focus;\n"
	"float focus;\n"
	"float blur(float z)\n"
	"{\n"
	"\tfloat start = focus * (1.0 + 0.3 / strength) + 1.5 / strength;\n"
	"\treturn smoothstep(start, start * 2.0 + 6.0 / strength, z);\n"
	"}\n"
	"void main()\n"
	"{\n"
	"\tvec4 encoded = texture(focus_texture, vec2(0.5));\n"
	"\tfocus = fixed_focus > 0.0 ? fixed_focus : exp2((encoded.r + encoded.g / 255.0) * %.4f + (%.4f));\n"
	"\tvec4 sharp = texture(color_texture, uv);\n"
	"\tfloat amount = blur(linear_depth(texture(depth_texture, uv).r));\n"
	"\tif (amount < 0.02)\n"
	"\t{\n"
	"\t\tresult = sharp;\n"
	"\t\treturn;\n"
	"\t}\n"
	"\tvec3 sum = sharp.rgb;\n"
	"\tfloat total = 1.0;\n"
	"\tfor (int index = 0; index < 16; index++)\n"
	"\t{\n"
	"\t\tfloat reach = sqrt((float(index) + 0.5) / 16.0);\n"
	"\t\tfloat angle = float(index) * 2.39996323;\n"
	"\t\tvec2 at = uv + vec2(cos(angle), sin(angle)) * reach * radius * amount;\n"
	"\t\tvec4 tap = texture(color_texture, at);\n"
	"\t\tfloat weight = smoothstep(0.75, 1.0, tap.a) * clamp(blur(linear_depth(texture(depth_texture, at).r)) * 4.0, 0.0, 1.0);\n"
	"\t\tsum += tap.rgb * weight;\n"
	"\t\ttotal += weight;\n"
	"\t}\n"
	"\tresult = vec4(mix(sharp.rgb, sum / total, amount), sharp.a);\n"
	"}\n";

/* the menu's FXAA (CubeEvil4's): edge smoothing along the luma gradient, the
direction of the edge from the four corners' luma, two taps along it and a
wider pair, the wider mix dropped when it leaves the neighbourhood's range
(a thin line stays a line). On the world and the weapon, before the HUD. */
static const char dof_fxaa[] =
	"uniform vec2 texel;\n"
	"const vec3 luma_weights = vec3(0.299, 0.587, 0.114);\n"
	"void main()\n"
	"{\n"
	"\tvec3 nw = texture(color_texture, uv + vec2(-1.0, -1.0) * texel).rgb;\n"
	"\tvec3 ne = texture(color_texture, uv + vec2(1.0, -1.0) * texel).rgb;\n"
	"\tvec3 sw = texture(color_texture, uv + vec2(-1.0, 1.0) * texel).rgb;\n"
	"\tvec3 se = texture(color_texture, uv + vec2(1.0, 1.0) * texel).rgb;\n"
	"\tvec4 middle = texture(color_texture, uv);\n"
	"\tfloat lnw = dot(nw, luma_weights), lne = dot(ne, luma_weights), lsw = dot(sw, luma_weights);\n"
	"\tfloat lse = dot(se, luma_weights), lm = dot(middle.rgb, luma_weights);\n"
	"\tfloat lmin = min(lm, min(min(lnw, lne), min(lsw, lse)));\n"
	"\tfloat lmax = max(lm, max(max(lnw, lne), max(lsw, lse)));\n"
	"\tvec2 direction = vec2(-((lnw + lne) - (lsw + lse)), (lnw + lsw) - (lne + lse));\n"
	"\tfloat reduce = max((lnw + lne + lsw + lse) * 0.25 * 0.125, 1.0 / 128.0);\n"
	"\tdirection = clamp(direction / (min(abs(direction.x), abs(direction.y)) + reduce), vec2(-8.0), vec2(8.0)) * texel;\n"
	"\tvec3 a = 0.5 * (texture(color_texture, uv + direction * (1.0 / 3.0 - 0.5)).rgb +\n"
	"\t\ttexture(color_texture, uv + direction * (2.0 / 3.0 - 0.5)).rgb);\n"
	"\tvec3 b = a * 0.5 + 0.25 * (texture(color_texture, uv + direction * -0.5).rgb +\n"
	"\t\ttexture(color_texture, uv + direction * 0.5).rgb);\n"
	"\tfloat lb = dot(b, luma_weights);\n"
	"\tresult = vec4((lb < lmin || lb > lmax) ? a : b, middle.a);\n"
	"}\n";

static GLuint dof_program(const char *fragment_body, const char *what)
{
	char vertex_source[512], fragment_source[4096];
	GLuint vertex, fragment, program;
	GLint linked = 0;

	snprintf(vertex_source, sizeof(vertex_source), "#version %s\n%s", xgpu_capabilities.shading_language, dof_vertex);
	snprintf(fragment_source, sizeof(fragment_source), "#version %s\n%s%s", xgpu_capabilities.shading_language,
		dof_common, fragment_body);
	vertex = compile_shader(GL_VERTEX_SHADER, vertex_source, what);
	fragment = compile_shader(GL_FRAGMENT_SHADER, fragment_source, what);
	if (!vertex || !fragment)
		return 0;
	program = glCreateProgram();
	glAttachShader(program, vertex);
	glAttachShader(program, fragment);
	glLinkProgram(program);
	glDeleteShader(vertex);
	glDeleteShader(fragment);
	glGetProgramiv(program, GL_LINK_STATUS, &linked);
	if (!linked)
	{
		char log[2048];

		glGetProgramInfoLog(program, sizeof(log), NULL, log);
		platform_log("cannot link the %s program: %s", what, log);
		return 0;
	}
	glUseProgram(program);
	glUniform1i(glGetUniformLocation(program, "color_texture"), 0);
	glUniform1i(glGetUniformLocation(program, "depth_texture"), 1);
	glUniform1i(glGetUniformLocation(program, "focus_texture"), 2);
	return program;
}

static void dof_texture(GLuint texture, GLenum internal, GLsizei width, GLsizei height, GLenum format, GLenum type,
	GLint filter)
{
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexImage2D(GL_TEXTURE_2D, 0, (GLint)internal, width, height, 0, format, type, NULL);
}

/* the programs once, the copy at the screen's size */
static BOOL dof_prepare(GLsizei width, GLsizei height)
{
	if (!dof.ready)
	{
		char focus[2048], blur[4096];
		int index;

		snprintf(focus, sizeof(focus), dof_focus, DOF_LOW_LOG2, DOF_RANGE_LOG2);
		snprintf(blur, sizeof(blur), dof_blur, DOF_RANGE_LOG2, DOF_LOW_LOG2);
		dof.mask_program = dof_program(dof_mask, "depth of field mask");
		dof.focus_program = dof_program(focus, "depth of field focus");
		dof.blur_program = dof_program(blur, "depth of field blur");
		dof.fxaa_program = dof_program(dof_fxaa, "FXAA");
		if (!dof.mask_program || !dof.focus_program || !dof.blur_program || !dof.fxaa_program)
		{
			platform_log("depth of field and FXAA: not available (their shaders)");
			dof.failed = TRUE;
			xgpu_gl_state_invalidate();
			return FALSE;
		}
		dof.focus_clip = glGetUniformLocation(dof.focus_program, "clip");
		dof.focus_rate = glGetUniformLocation(dof.focus_program, "rate");
		dof.blur_clip = glGetUniformLocation(dof.blur_program, "clip");
		dof.blur_radius = glGetUniformLocation(dof.blur_program, "radius");
		dof.blur_strength = glGetUniformLocation(dof.blur_program, "strength");
		dof.blur_fixed_focus = glGetUniformLocation(dof.blur_program, "fixed_focus");
		dof.fxaa_texel = glGetUniformLocation(dof.fxaa_program, "texel");
		glGenVertexArrays(1, &dof.vertex_array);
		glGenTextures(1, &dof.color);
		glGenTextures(1, &dof.depth);
		glGenFramebuffers(1, &dof.framebuffer);
		glGenTextures(2, dof.focus);
		glGenFramebuffers(2, dof.focus_framebuffer);
		for (index = 0; index < 2; index++)
		{
			dof_texture(dof.focus[index], GL_RGBA8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, GL_NEAREST);
			glBindFramebuffer(GL_FRAMEBUFFER, dof.focus_framebuffer[index]);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dof.focus[index], 0);
		}
		dof.ready = TRUE;
		platform_log("depth of field and FXAA: ready");
	}
	if (dof.width != width || dof.height != height)
	{
		GLenum draw_buffer = GL_COLOR_ATTACHMENT0;

		dof_texture(dof.color, GL_RGBA8, width, height, GL_RGBA, GL_UNSIGNED_BYTE, GL_LINEAR);
		dof_texture(dof.depth, GL_DEPTH24_STENCIL8, width, height, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, GL_NEAREST);
		glBindFramebuffer(GL_FRAMEBUFFER, dof.framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dof.color, 0);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, dof.depth, 0);
		glDrawBuffers(1, &draw_buffer);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
		{
			platform_log("depth of field and FXAA: not available (their %dx%d copy)", (int)width, (int)height);
			dof.failed = TRUE;
			xgpu_gl_state_invalidate();
			return FALSE;
		}
		dof.width = width;
		dof.height = height;
	}
	return TRUE;
}

static void dof_bind_textures(GLuint focus)
{
	GLuint textures[3];
	int unit;

	textures[0] = dof.color;
	textures[1] = dof.depth;
	textures[2] = focus;
	for (unit = 0; unit < 3; unit++)
	{
		glActiveTexture(GL_TEXTURE0 + (GLenum)unit);
		glBindTexture(GL_TEXTURE_2D, textures[unit]);
		glBindSampler((GLuint)unit, 0);
	}
}

/* the menu's depth of field, then its FXAA, on the world as render_window
has drawn it so far (before the lens flares, the HUD and the menus) */
/* Logcat once each time what happens changes: drawn, or why not */
static void post_process_say(int state, const char *what, long width, long height)
{
	static int said = -1;

	if (state == said)
		return;
	said = state;
	platform_log("depth of field / FXAA: %s (%ldx%ld)", what, width, height);
}

void xgpu_post_process(float z_near, float z_far)
{
	struct render_target_entry *color, *depth;
	GLuint game_framebuffer;
	GLsizei width, height;
	BOOL has_depth, blur, smooth, fixed;
	int next, strength;

	if (dof.failed)
		return;
	strength = host_settings_depth_of_field();
	fixed = host_settings_depth_of_field_static() != 0;
	blur = strength > 0 && z_near > 0.0f && z_far > z_near;
	smooth = host_settings_fxaa() != 0;
	if (!blur && !smooth)
		return;
	color = render_target_get(device.render_target);
	depth = render_target_get(device.depth_stencil);
	if (!color || color->target.depth || !color->screen)
	{
		post_process_say(1, "not on the screen's target", color ? (long)color->target.width : 0,
			color ? (long)color->target.height : 0);
		return;
	}
	if (!depth || !depth->target.depth || !depth->screen ||
		color->target.gl_width != depth->target.gl_width || color->target.gl_height != depth->target.gl_height)
		blur = FALSE;
	if (!blur && !smooth)
		return;
	width = (GLsizei)color->target.gl_width;
	height = (GLsizei)color->target.gl_height;
	if (!bind_targets(&has_depth))
		return;
	if (!has_depth)
		blur = FALSE;
	if (!blur && !smooth)
	{
		post_process_say(2, "no depth to focus with", (long)width, (long)height);
		return;
	}
	post_process_say(blur && smooth ? 3 : blur ? 4 : 5, blur && smooth ? "depth of field and FXAA drawn" :
		blur ? "depth of field drawn" : "FXAA drawn", (long)width, (long)height);
	game_framebuffer = gl_state.framebuffer;
	if (!dof_prepare(width, height))
		return;

	glBindVertexArray(dof.vertex_array);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_DEPTH_TEST);
	glDepthMask(GL_FALSE);
	glDisable(GL_BLEND);
	glDisable(GL_CULL_FACE);
	glDisable(GL_POLYGON_OFFSET_FILL);
	if (blur)
	{
		/* the screen as it is: color, depth and the weapon's stencil */
		glBindFramebuffer(GL_READ_FRAMEBUFFER, game_framebuffer);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dof.framebuffer);
		glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
			GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
		/* the copy's alpha: 1 the world, 0 the weapon */
		glBindFramebuffer(GL_FRAMEBUFFER, dof.framebuffer);
		glViewport(0, 0, width, height);
		glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glEnable(GL_STENCIL_TEST);
		glStencilMask(0);
		glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
		glStencilFunc(GL_EQUAL, 1, 1);
		glUseProgram(dof.mask_program);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		/* the focus, from where it was (afresh after frames without); Static
		has none to follow */
		glDisable(GL_STENCIL_TEST);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
		if (fixed)
		{
			next = dof.focus_current;
			dof.last_frame = 0;
		}
		else
		{
			if (dof.last_frame + 2 < device.frame || dof.last_frame > device.frame)
			{
				glBindFramebuffer(GL_FRAMEBUFFER, dof.focus_framebuffer[dof.focus_current]);
				glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
				glClear(GL_COLOR_BUFFER_BIT);
			}
			next = 1 - dof.focus_current;
			glBindFramebuffer(GL_FRAMEBUFFER, dof.focus_framebuffer[next]);
			glViewport(0, 0, 1, 1);
			glUseProgram(dof.focus_program);
			glUniform2f(dof.focus_clip, z_near, z_far);
			/* about a third of a second to settle at 30 frames a second, as long at 60 */
			glUniform1f(dof.focus_rate, halo_interpolation_enabled() ? 0.05f : 0.1f);
			dof_bind_textures(dof.focus[dof.focus_current]);
			glDrawArrays(GL_TRIANGLES, 0, 3);
			dof.focus_current = next;
		}
		/* the world again, blurred behind the focus; not the weapon, not alpha */
		glBindFramebuffer(GL_FRAMEBUFFER, game_framebuffer);
		glViewport(0, 0, width, height);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
		glEnable(GL_STENCIL_TEST);
		glStencilFunc(GL_EQUAL, 0, 1);
		glUseProgram(dof.blur_program);
		glUniform2f(dof.blur_clip, z_near, z_far);
		glUniform2f(dof.blur_radius, DOF_RADIUS * (float)strength / 100.0f * (float)height / (float)width,
			DOF_RADIUS * (float)strength / 100.0f);
		glUniform1f(dof.blur_strength, (float)strength / 100.0f);
		glUniform1f(dof.blur_fixed_focus, fixed ? DOF_STATIC_FOCUS : 0.0f);
		dof_bind_textures(dof.focus[next]);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glDisable(GL_STENCIL_TEST);
		if (!fixed)
			dof.last_frame = device.frame;
	}
	if (smooth)
	{
		/* the screen (the depth of field's result) copied, then smoothed back
		into it; its alpha as it is */
		glBindFramebuffer(GL_READ_FRAMEBUFFER, game_framebuffer);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dof.framebuffer);
		glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		glBindFramebuffer(GL_FRAMEBUFFER, game_framebuffer);
		glViewport(0, 0, width, height);
		glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
		glUseProgram(dof.fxaa_program);
		glUniform2f(dof.fxaa_texel, 1.0f / (float)width, 1.0f / (float)height);
		dof_bind_textures(dof.focus[dof.focus_current]);
		glDrawArrays(GL_TRIANGLES, 0, 3);
	}

	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glBindVertexArray(device.vertex_array);
	xgpu_gl_state_invalidate();
}
#endif
