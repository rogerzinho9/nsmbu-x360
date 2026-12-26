// The console loads no shared libraries and a title carries no symbol table, so every lookup finds nothing. The
// runtime uses dladdr only to name functions in its logs.
#ifndef X360_DLFCN_H
#define X360_DLFCN_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	const char *dli_fname;
	void *dli_fbase;
	const char *dli_sname;
	void *dli_saddr;
} Dl_info;

#define RTLD_DEFAULT ((void *)0)
#define RTLD_LAZY    1
#define RTLD_NOW     2

static inline int dladdr(const void *address, Dl_info *info)
{
	(void)address;
	(void)info;
	return 0;
}

static inline void *dlsym(void *handle, const char *name)
{
	(void)handle;
	(void)name;
	return 0;
}

#ifdef __cplusplus
}
#endif

#endif
