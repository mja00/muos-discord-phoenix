// LD_PRELOAD shim for Phoenix: starts CEF with its sandbox off.
//
// muOS runs apps as root, and Chromium refuses to start as root with the sandbox on. Phoenix's CEF
// host loads libcef with dlopen and builds CEF's settings itself, so neither its command line nor its
// environment can turn the sandbox off. The shim hands Phoenix a cef_initialize that sets
// cef_settings_t.no_sandbox (the field after `size` in every CEF version); CEF then passes
// --no-sandbox on to the renderer and GPU processes it starts.

#define _GNU_SOURCE
#include <dlfcn.h>
#include <stddef.h>
#include <string.h>

typedef struct {
	size_t size;
	int no_sandbox;
} cef_settings_head;

typedef int (*cef_initialize_fn)(const void *args, const cef_settings_head *settings, void *app, void *sandbox_info);
typedef void *(*dlsym_fn)(void *, const char *);

static cef_initialize_fn real_cef_initialize;

static dlsym_fn real_dlsym(void) {
	static dlsym_fn real;
	if (!real) real = (dlsym_fn)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
	if (!real) real = (dlsym_fn)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
	return real;
}

static int cef_initialize_without_sandbox(const void *args, const cef_settings_head *settings, void *app,
                                          void *sandbox_info) {
	if (!settings || settings->size < sizeof *settings) return real_cef_initialize(args, settings, app, sandbox_info);
	unsigned char copy[settings->size];
	memcpy(copy, settings, settings->size);
	((cef_settings_head *)copy)->no_sandbox = 1;
	return real_cef_initialize(args, (const cef_settings_head *)copy, app, sandbox_info);
}

void *dlsym(void *handle, const char *name) {
	void *symbol = real_dlsym()(handle, name);
	if (symbol && !strcmp(name, "cef_initialize")) {
		real_cef_initialize = (cef_initialize_fn)symbol;
		return (void *)cef_initialize_without_sandbox;
	}
	return symbol;
}
