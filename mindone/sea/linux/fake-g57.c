/* A pretend Mali-G57 r0p1 behind the structures of the phone's own kernel driver. Jobs end at once. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <linux/types.h>
typedef __u32 u32; typedef __u64 u64; typedef __u8 u8; typedef __u16 u16;
#define CONFIG_MALI_MTK_GPU_BM_2 1
#define IS_ENABLED(x) 1
#define MALI_USE_CSF 0
#include <uapi/gpu/arm/midgard/mali_base_kernel.h>
#include <uapi/gpu/arm/midgard/mali_kbase_ioctl.h>
#include <linux/dma-heap.h>
#include <linux/dma-buf.h>
static int (*r_open)(const char *, int, ...), (*r_close)(int), (*r_ioctl)(int, unsigned long, ...), (*r_poll)(struct pollfd *, nfds_t, int);
static ssize_t (*r_read)(int, void *, size_t);
static void *(*r_mmap)(void *, size_t, int, int, int, off_t);
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static int mali = -1, mali2 = -1, heap = -1, ready, verbose;
static struct base_jd_event_v2 ev[4096]; static unsigned evr, evw;
static struct { u64 cookie, size; int fd; } al[65536]; static unsigned nal;
static unsigned long jobs, allocs, imports;
#define L(...) do { if (verbose) fprintf(stderr, "fk: " __VA_ARGS__); } while (0)
static void done(void) { fprintf(stderr, "fk: %lu atoms, %lu allocations, %lu imports\n", jobs, allocs, imports); }
__attribute__((constructor)) static void in(void)
{
	r_open = dlsym(RTLD_NEXT, "open"); r_close = dlsym(RTLD_NEXT, "close"); r_ioctl = dlsym(RTLD_NEXT, "ioctl");
	r_poll = dlsym(RTLD_NEXT, "poll"); r_read = dlsym(RTLD_NEXT, "read"); r_mmap = dlsym(RTLD_NEXT, "mmap");
	verbose = !!getenv("FK"); atexit(done);
}
static char md[4096];
static int is(const char *p, const char *q) { return !strcmp(p, q); }
int access(const char *p, int m)
{
	int (*f)(const char *, int) = dlsym(RTLD_NEXT, "access");
	if (is(p, "/dev/mali0") || is(p, "/dev/dma_heap/system")) return 0;
	return f(p, m);
}
int open(const char *p, int fl, ...)
{
	va_list a; va_start(a, fl); int m = va_arg(a, int); va_end(a);
	if (is(p, "/dev/mali0")) { int f = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK); md[f] = 1; L("open mali %d\n", f); return f; }
	if (is(p, "/dev/dma_heap/system")) return heap = eventfd(0, EFD_CLOEXEC);
	return r_open(p, fl, m);
}
int open64(const char *p, int fl, ...) { va_list a; va_start(a, fl); int m = va_arg(a, int); va_end(a); return open(p, fl, m); }
static int ism(int fd) { return fd >= 0 && fd < 4096 && md[fd]; }
int fcntl64(int fd, int c, ...) { va_list a; va_start(a, c); void *x = va_arg(a, void *); va_end(a); static int (*f)(int, int, ...); if (!f) f = dlsym(RTLD_NEXT, "fcntl64"); int n = f(fd, c, x); if (ism(fd) && n >= 0 && (c == F_DUPFD || c == F_DUPFD_CLOEXEC)) md[n] = 1; return n; }
int fcntl(int fd, int c, ...) { va_list a; va_start(a, c); void *x = va_arg(a, void *); va_end(a); return fcntl64(fd, c, x); }
int close(int fd) { if (fd >= 0 && fd < 4096) md[fd] = 0; if (fd == heap) heap = -1; return r_close(fd); }
static const struct { u16 k; u8 s; u64 v; } prop[] = {
	{ KBASE_GPUPROP_PRODUCT_ID, 2, 0x9093 }, { KBASE_GPUPROP_VERSION_STATUS, 2, 0 }, { KBASE_GPUPROP_MINOR_REVISION, 2, 1 }, { KBASE_GPUPROP_MAJOR_REVISION, 2, 0 },
	{ KBASE_GPUPROP_RAW_SHADER_PRESENT, 3, 3 }, { KBASE_GPUPROP_RAW_TILER_PRESENT, 3, 1 }, { KBASE_GPUPROP_RAW_L2_PRESENT, 3, 1 },
	{ KBASE_GPUPROP_RAW_L2_FEATURES, 2, 0x07120206 }, { KBASE_GPUPROP_RAW_CORE_FEATURES, 2, 0 }, { KBASE_GPUPROP_RAW_MEM_FEATURES, 2, 1 },
	{ KBASE_GPUPROP_RAW_MMU_FEATURES, 2, 0x2830 }, { KBASE_GPUPROP_RAW_AS_PRESENT, 2, 0xff }, { KBASE_GPUPROP_RAW_JS_PRESENT, 2, 7 },
	{ KBASE_GPUPROP_RAW_TILER_FEATURES, 2, 0x809 }, { KBASE_GPUPROP_RAW_TEXTURE_FEATURES_0, 2, 0xc1ffff9e }, { KBASE_GPUPROP_RAW_TEXTURE_FEATURES_1, 2, 0xffff },
	{ KBASE_GPUPROP_RAW_TEXTURE_FEATURES_2, 2, 0x9f81ffff }, { KBASE_GPUPROP_RAW_TEXTURE_FEATURES_3, 2, 0 }, { KBASE_GPUPROP_RAW_GPU_ID, 3, 0x90930010 },
	{ KBASE_GPUPROP_RAW_THREAD_MAX_THREADS, 2, 0x400 }, { KBASE_GPUPROP_RAW_THREAD_MAX_WORKGROUP_SIZE, 2, 0x400 }, { KBASE_GPUPROP_RAW_THREAD_MAX_BARRIER_SIZE, 2, 0x400 },
	{ KBASE_GPUPROP_RAW_THREAD_FEATURES, 2, 0x04010000 }, { KBASE_GPUPROP_RAW_COHERENCY_MODE, 2, 31 }, { KBASE_GPUPROP_TLS_ALLOC, 2, 0x400 },
};
static u64 cook(u64 size, int fd) { al[nal].cookie = BASE_MEM_COOKIE_BASE + ((u64)(nal & 63) << 12); al[nal].size = size; al[nal].fd = fd; return al[nal++].cookie; }
int ioctl(int fd, unsigned long rq, ...)
{
	va_list a; va_start(a, rq); void *p = va_arg(a, void *); va_end(a);
	rq = (u32)rq;
	if (fd == heap && heap >= 0) {
		struct dma_heap_allocation_data *d = p;
		if (rq != (u32)DMA_HEAP_IOCTL_ALLOC) { errno = ENOTTY; return -1; }
		d->fd = memfd_create("dmabuf", MFD_CLOEXEC); ftruncate(d->fd, d->len); return 0;
	}
	if (rq == (u32)DMA_BUF_IOCTL_SYNC) return 0;
	if (!ism(fd)) return r_ioctl(fd, rq, p);
	pthread_mutex_lock(&lk); int r = 0;
	switch (rq) {
	case (u32)KBASE_IOCTL_VERSION_CHECK: { struct kbase_ioctl_version_check *v = p; v->major = BASE_UK_VERSION_MAJOR; v->minor = BASE_UK_VERSION_MINOR; L("uAPI %d.%d\n", v->major, v->minor); ready = 1; break; }
	case (u32)KBASE_IOCTL_SET_FLAGS: case (u32)KBASE_IOCTL_MEM_EXEC_INIT: case (u32)KBASE_IOCTL_MEM_JIT_INIT:
	case (u32)KBASE_IOCTL_MEM_SYNC: case (u32)KBASE_IOCTL_MEM_FREE: case (u32)KBASE_IOCTL_MEM_COMMIT: case (u32)KBASE_IOCTL_MEM_FLAGS_CHANGE: break;
	case (u32)KBASE_IOCTL_GET_GPUPROPS: {
		struct kbase_ioctl_get_gpuprops *g = p; u8 b[512]; int n = 0;
		for (unsigned i = 0; i < sizeof(prop) / sizeof(*prop); i++) { u32 k = prop[i].k << 2 | prop[i].s; memcpy(b + n, &k, 4); n += 4; memcpy(b + n, &prop[i].v, 1 << prop[i].s); n += 1 << prop[i].s; }
		if (g->size) { if (g->size < n) { errno = EINVAL; r = -1; break; } memcpy((void *)g->buffer, b, n); }
		r = n; break; }
	case (u32)KBASE_IOCTL_MEM_ALLOC: {
		union kbase_ioctl_mem_alloc *m = p; u64 fl = m->in.flags, sz = m->in.va_pages << 12; allocs++;
		if (fl & ~(u64)BASE_MEM_FLAGS_INPUT_MASK) { fprintf(stderr, "fk: alloc flags %llx the kernel does not take\n", fl & ~(u64)BASE_MEM_FLAGS_INPUT_MASK); errno = ENOMEM; r = -1; break; }
		u64 c = cook(sz, -1); m->out.flags = (fl & BASE_MEM_FLAGS_QUERYABLE) | BASE_MEM_SAME_VA; m->out.gpu_va = c; L("alloc %llu flags %llx\n", sz, fl); break; }
	case (u32)KBASE_IOCTL_MEM_IMPORT: {
		union kbase_ioctl_mem_import *m = p; int h = *(int *)m->in.phandle; struct stat s; imports++; fstat(h, &s);
		u64 c = cook(s.st_size, dup(h)); u64 fl = m->in.flags; m->out.va_pages = s.st_size >> 12; m->out.flags = fl | BASE_MEM_NEED_MMAP; m->out.gpu_va = c; L("import %ld flags %llx\n", (long)s.st_size, fl); break; }
	case (u32)KBASE_IOCTL_JOB_SUBMIT: {
		struct kbase_ioctl_job_submit *j = p; int v2 = j->stride == sizeof(struct base_jd_atom_v2);
		if (!v2 && j->stride != sizeof(struct base_jd_atom)) { L("stride %u refused (%zu, %zu)\n", j->stride, sizeof(struct base_jd_atom_v2), sizeof(struct base_jd_atom)); errno = EINVAL; r = -1; break; }
		for (u32 i = 0; i < j->nr_atoms; i++) {
			struct base_jd_atom at = { 0 }; char *q = (char *)j->addr + i * j->stride;
			if (v2) memcpy(&at.jc, q, j->stride); else memcpy(&at, q, j->stride);
			struct base_jd_event_v2 *e = &ev[evw++ % 4096]; e->event_code = BASE_JD_EVENT_DONE; e->atom_number = at.atom_number; e->udata = at.udata;
			jobs++; L("atom %u jc %llx req %x nr_extres %u frame %u\n", at.atom_number, at.jc, at.core_req, at.nr_extres, at.frame_nr);
			u64 one = 1; write(fd, &one, 8);
		}
		break; }
	default: fprintf(stderr, "fk: ioctl %u size %u\n", (unsigned)_IOC_NR(rq), (unsigned)_IOC_SIZE(rq)); errno = _IOC_NR(rq) == 52 ? EPERM : ENOTTY; r = -1;
	}
	pthread_mutex_unlock(&lk); return r;
}
ssize_t read(int fd, void *b, size_t n)
{
	if (!ism(fd)) return r_read(fd, b, n);
	size_t k = 0; pthread_mutex_lock(&lk);
	while (k + sizeof(*ev) <= n && evr != evw) { memcpy((char *)b + k, &ev[evr++ % 4096], sizeof(*ev)); k += sizeof(*ev); }
	if (evr == evw) { u64 x; r_read(fd, &x, 8); }
	pthread_mutex_unlock(&lk); if (!k) { errno = EAGAIN; return -1; } return k;
}
void *mmap(void *ad, size_t n, int pr, int fl, int fd, off_t o)
{
	if (!ism(fd)) return r_mmap(ad, n, pr, fl, fd, o);
	if ((u64)o == BASE_MEM_MAP_TRACKING_HANDLE || !o) return r_mmap(ad, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	for (unsigned i = nal; i--;) if (al[i].cookie == (u64)o) {
		if (al[i].fd >= 0) return r_mmap(ad, n, PROT_READ | PROT_WRITE, MAP_SHARED, al[i].fd, 0);
		return r_mmap(ad, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	}
	return r_mmap(ad, n, pr, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}
void *mmap64(void *ad, size_t n, int pr, int fl, int fd, off_t o) { return mmap(ad, n, pr, fl, fd, o); }
