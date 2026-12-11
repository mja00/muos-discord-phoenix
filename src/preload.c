// LD_PRELOAD shim for Phoenix: fixes what keeps parts of it from starting on muOS.
//
// CEF sandbox: muOS runs apps as root, and Chromium refuses to start as root with the sandbox on.
// Phoenix's CEF host loads libcef with dlopen and builds CEF's settings itself, so neither its
// command line nor its environment can turn the sandbox off. The shim hands Phoenix a cef_initialize
// that sets cef_settings_t.no_sandbox (the field after `size` in every CEF version); CEF then passes
// --no-sandbox on to the renderer and GPU processes it starts.
//
// Old kernels: handheld kernels (4.9 on the H700) reject memfd flags and seals added later
// (MFD_NOEXEC_SEAL and MFD_EXEC in 6.3, F_SEAL_FUTURE_WRITE in 5.1, F_SEAL_EXEC in 6.3) with
// EINVAL, which stops Phoenix sharing frames with its OpenH264 helper. The shim retries without them.

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define NEW_MFD_FLAGS (0x0008U | 0x0010U)  // MFD_NOEXEC_SEAL, MFD_EXEC
#define NEW_SEALS (0x0010 | 0x0020)        // F_SEAL_FUTURE_WRITE, F_SEAL_EXEC

typedef struct {
	size_t size;
	int no_sandbox;
} cef_settings_head;

typedef int (*cef_initialize_fn)(const void *args, const cef_settings_head *settings, void *app, void *sandbox_info);
typedef void *(*dlsym_fn)(void *, const char *);
typedef int (*memfd_create_fn)(const char *, unsigned int);
typedef int (*fcntl_fn)(int, int, ...);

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

int memfd_create(const char *name, unsigned int flags) {
	static memfd_create_fn real;
	if (!real) real = (memfd_create_fn)real_dlsym()(RTLD_NEXT, "memfd_create");
	int fd = real(name, flags);
	if (fd < 0 && errno == EINVAL && (flags & NEW_MFD_FLAGS)) {
		// MFD_NOEXEC_SEAL implies sealing, which callers then rely on.
		unsigned int old = (flags & ~NEW_MFD_FLAGS) | ((flags & 0x0008U) ? MFD_ALLOW_SEALING : 0);
		fd = real(name, old);
		if (fd >= 0) fprintf(stderr, "phoenix-preload: memfd_create flags 0x%x -> 0x%x\n", flags, old);
	}
	return fd;
}

static int add_seals(fcntl_fn real, int fd, int cmd, void *arg) {
	int result = real(fd, cmd, arg);
	int seals = (int)(long)arg;
	if (result < 0 && errno == EINVAL && cmd == F_ADD_SEALS && (seals & NEW_SEALS)) {
		result = (seals & ~NEW_SEALS) ? real(fd, cmd, (long)(seals & ~NEW_SEALS)) : 0;
		if (result == 0) fprintf(stderr, "phoenix-preload: dropped seals 0x%x\n", seals & NEW_SEALS);
	}
	return result;
}

int fcntl(int fd, int cmd, ...) {
	static fcntl_fn real;
	if (!real) real = (fcntl_fn)real_dlsym()(RTLD_NEXT, "fcntl");
	va_list ap;
	va_start(ap, cmd);
	void *arg = va_arg(ap, void *);
	va_end(ap);
	return add_seals(real, fd, cmd, arg);
}

int fcntl64(int fd, int cmd, ...) {
	static fcntl_fn real;
	if (!real) real = (fcntl_fn)real_dlsym()(RTLD_NEXT, "fcntl64");
	va_list ap;
	va_start(ap, cmd);
	void *arg = va_arg(ap, void *);
	va_end(ap);
	return add_seals(real, fd, cmd, arg);
}
