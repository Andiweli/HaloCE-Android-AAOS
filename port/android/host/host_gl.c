/*
HOST_GL.C

OpenGL ES for the guest. Its generated entry points (guest_gl.c) import
hostgl_<function>, resolved here to the driver's function; the arguments
already have host types by then. Only strings need copying back.
*/

#include "host.h"

#include <EGL/egl.h>
#include <GLES3/gl32.h>
#include <dlfcn.h>
#include <string.h>

void *host_gl_resolve(const char *name)
{
	static void *library;
	void *function = NULL;

	if (!library)
		library = dlopen("libGLESv3.so", RTLD_NOW | RTLD_GLOBAL);
	if (library)
		function = dlsym(library, name);
	if (!function)
		function = (void *)eglGetProcAddress(name);
	return host_gfx_wrap(name,function);
}

void host_gl_get_string(uint32_t name, int index, char *buffer, uint32_t size)
{
	const GLubyte *text = index >= 0 ? glGetStringi(name, (GLuint)index) : glGetString(name);

	if (!size)
		return;
	buffer[0] = 0;
	if (text)
	{
		strncpy(buffer, (const char *)text, size - 1);
		buffer[size - 1] = 0;
	}
}

int host_gl_has_extension(const char *name)
{
	GLint count = 0, index;

	glGetIntegerv(GL_NUM_EXTENSIONS, &count);
	for (index = 0; index < count; index++)
	{
		const char *extension = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)index);

		if (extension && !strcmp(extension, name))
			return 1;
	}
	return 0;
}

/* one 32-bit word of a buffer object (the visibility test counters of
d3d8_gl.c); ES has no glGetBufferSubData, and the mapping it offers
instead is a host pointer */
uint32_t host_gl_read_buffer_word(uint32_t buffer, uint32_t offset)
{
	uint32_t value = 0;
	GLint previous = 0;
	const void *mapping;

	glGetIntegerv(GL_ATOMIC_COUNTER_BUFFER_BINDING, &previous);
	glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, buffer);
	/* A synchronized map waits for the GPU, but shader atomic-counter
	writes also need to become visible to buffer mapping. This helper is
	used only with the ES 3.1+ fragment-counter path. */
	glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
	mapping = glMapBufferRange(GL_ATOMIC_COUNTER_BUFFER, offset, sizeof(value), GL_MAP_READ_BIT);
	if (mapping)
	{
		memcpy(&value, mapping, sizeof(value));
		glUnmapBuffer(GL_ATOMIC_COUNTER_BUFFER);
	}
	glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, (GLuint)previous);
	return value;
}

/* count words of a buffer object with one mapping (the deferred visibility
counters of d3d8_gl.c, read once the GPU has finished the frame that wrote
them, so the mapping does not wait) */
void host_gl_read_buffer_words(uint32_t buffer, uint32_t offset, uint32_t count, uint32_t *words)
{
	GLint previous = 0;
	const void *mapping;

	if (!count)
		return;
	memset(words, 0, count * sizeof(*words));
	glGetIntegerv(GL_ATOMIC_COUNTER_BUFFER_BINDING, &previous);
	glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, buffer);
	glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
	mapping = glMapBufferRange(GL_ATOMIC_COUNTER_BUFFER, offset, count * sizeof(*words), GL_MAP_READ_BIT);
	if (mapping)
	{
		memcpy(words, mapping, count * sizeof(*words));
		glUnmapBuffer(GL_ATOMIC_COUNTER_BUFFER);
	}
	glBindBuffer(GL_ATOMIC_COUNTER_BUFFER, (GLuint)previous);
}

/* The renderer streams each frame's vertices and indices into the next of
a ring of buffers (d3d8_gl.c). A fence marks the end of each frame's work,
and a buffer is written again only once the GPU has passed the fence of the
frame that last used it: drivers queue several frames, and a draw still
waiting to run would otherwise read a later frame's vertices. */
#define FRAME_FENCE_SLOTS 8

static GLsync frame_fences[FRAME_FENCE_SLOTS];

static void finish_frame_without_fence(void)
{
	static int reported;

	if (!reported)
	{
		host_logf(HOST_LOG_WARN, "GPU: frame fence unavailable or incomplete; finishing queued work before buffer reuse");
		reported = 1;
	}
	glFinish();
}

void host_gl_fence_frame(uint32_t slot)
{
	if (slot >= FRAME_FENCE_SLOTS)
		return;
	if (frame_fences[slot])
		glDeleteSync(frame_fences[slot]);
	frame_fences[slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	if (!frame_fences[slot])
		finish_frame_without_fence();
}

void host_gl_wait_frame(uint32_t slot)
{
	GLenum status;

	if (slot >= FRAME_FENCE_SLOTS || !frame_fences[slot])
		return;
	/* A timeout or failed wait does not release the GPU's ownership of the
	ring slot. Its next unsynchronized upload must wait for completion too. */
	status = glClientWaitSync(frame_fences[slot], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
	if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
		finish_frame_without_fence();
	glDeleteSync(frame_fences[slot]);
	frame_fences[slot] = NULL;
}

/* writes data into the buffer bound to target. The renderer streams a
range per draw, so a frame makes hundreds of these, and the cost per call
rather than per byte is what a frame is made of.

GL_MAP_INVALIDATE_RANGE_BIT was what made that cost ruinous. It tells the
driver the range's previous contents are undefined and must be discarded,
which is the very work GL_MAP_UNSYNCHRONIZED_BIT exists to avoid: that one
promises the caller that no queued draw is reading the range. Asked to do
both, Adreno pays for the discard - about 0.85 ms a call on a Galaxy Z
Flip 4, whatever the range written - and with a few hundred calls a frame
that came to 96% of a 550 ms frame at 1.8 fps, with the GPU idle throughout.

Without the invalidation the same call is well under a microsecond and the
same game runs at the display's refresh rate. The promise unsynchronized
makes still holds: the renderer only writes ranges that no queued draw reads,
because host_gl_wait_frame releases the ring slot first. */
void host_gl_buffer_write(uint32_t target, uint32_t offset, uint32_t size, const void *data)
{
	host_gfx_upload(target,offset,size,data);
	/* Persistent mirror buffers are filled incrementally while earlier
	 * ranges may still be in use. Patch20 captured nonzero CPU geometry
	 * paired with zero GPU pages at unchanged write generations. Use the
	 * ordered update path for this buffer class, including first uploads.
	 * Keep unsynchronized mapping for the fence-managed streaming ring.
	 * GL_COPY_WRITE_BUFFER is used only by mirror_refresh at this call site.
	 * No glFinish, per-draw readback, or whole-buffer reallocation is needed. */
	if (target == GL_COPY_WRITE_BUFFER)
	{
		glBufferSubData(target, offset, size, data);
		return;
	}
	void *mapping = glMapBufferRange(target, offset, size,
		GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);

	if (!mapping)
	{
		glBufferSubData(target, offset, size, data);
		return;
	}
	memcpy(mapping, data, size);
	host_gfx_upload_result(glUnmapBuffer(target));
}
