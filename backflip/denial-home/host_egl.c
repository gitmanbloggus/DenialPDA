/*
 * Host-side EGL shim for previewing the real glasshome scene without the
 * Backflip GPU.  It uses Mesa's surfaceless EGL + a pbuffer with an OpenGL
 * 2.1 compatibility context (the app is GL1/fixed-function), then dumps the
 * rendered frame as a PPM and exits.
 *
 * Build:
 *   gcc -O2 -D_GNU_SOURCE -I. glasshome.c host_egl.c -o out/glasshome-host \
 *       -lEGL -lGL -lm -ldl
 * Run:
 *   EGL_PLATFORM=surfaceless LIBGL_ALWAYS_SOFTWARE=1 \
 *       MESA_LOADER_DRIVER_OVERRIDE=llvmpipe A130_HOST=1 \
 *       HOST_SHOT=/tmp/opencode/home.ppm ./out/glasshome-host .
 */
#include <EGL/egl.h>
#include <GL/gl.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PW 320
#define PH 480

static void *real_sym(const char *name)
{
	void *p = dlsym(RTLD_NEXT, name);

	if (!p) {
		fprintf(stderr, "host-egl: no real %s: %s\n", name, dlerror());
		exit(1);
	}
	return p;
}

EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list,
			   EGLConfig *configs, EGLint config_size,
			   EGLint *num_config)
{
	static EGLBoolean (*real)(EGLDisplay, const EGLint *, EGLConfig *,
				  EGLint, EGLint *);
	static const EGLint attrs[] = {
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24,
		EGL_NONE
	};

	if (!real)
		real = real_sym("eglChooseConfig");
	(void)attrib_list;
	return real(dpy, attrs, configs, config_size, num_config);
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
				  EGLNativeWindowType win,
				  const EGLint *attrib_list)
{
	static EGLSurface (*real)(EGLDisplay, EGLConfig, const EGLint *);
	static const EGLint pattrs[] = {
		EGL_WIDTH, PW, EGL_HEIGHT, PH, EGL_NONE
	};

	if (!real)
		real = real_sym("eglCreatePbufferSurface");
	(void)win;
	(void)attrib_list;
	return real(dpy, config, pattrs);
}

EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config,
			    EGLContext share, const EGLint *attrib_list)
{
	static EGLContext (*real)(EGLDisplay, EGLConfig, EGLContext,
				  const EGLint *);
	static EGLBoolean (*bind)(EGLenum);
	static const EGLint attrs[] = {
		EGL_CONTEXT_MAJOR_VERSION, 2,
		EGL_CONTEXT_MINOR_VERSION, 1,
		EGL_NONE
	};

	if (!real) {
		real = real_sym("eglCreateContext");
		bind = real_sym("eglBindAPI");
	}
	bind(EGL_OPENGL_API);
	(void)attrib_list;
	return real(dpy, config, share, attrs);
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surf)
{
	static unsigned char pix[PW * PH * 4];
	const char *path = getenv("HOST_SHOT");
	int rb = 0;

	if (!path)
		path = "/tmp/opencode/host.ppm";
	(void)dpy;
	(void)surf;
	glFinish();
	glGetIntegerv(GL_READ_BUFFER, &rb);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, PW, PH, GL_RGBA, GL_UNSIGNED_BYTE, pix);

	FILE *f = fopen(path, "wb");
	if (!f) {
		perror(path);
		exit(1);
	}
	fprintf(f, "P6\n%d %d\n255\n", PW, PH);
	for (int y = PH - 1; y >= 0; y--)
		for (int x = 0; x < PW; x++)
			fwrite(&pix[(y * PW + x) * 4], 1, 3, f);
	fclose(f);
	fprintf(stderr, "host-egl: wrote %s (read buffer 0x%x)\n", path, rb);
	exit(0);
	return EGL_TRUE;
}

void egl_a130_set_rect(int x, int y, int w, int h)
{
	(void)x;
	(void)y;
	(void)w;
	(void)h;
}
