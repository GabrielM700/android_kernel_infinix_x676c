/*
 * mapper.mediatek.so: SMPTE ST 2094-50 for a gralloc that ends at type 23.
 *
 * Android 17 asks every buffer for StandardMetadataType::SMPTE2094_50 (24). The
 * Arm/MediaTek mapper of this vendor does not know the type. This library is loaded
 * in its place, hands everything else to the original and keeps the new metadata in
 * the buffer's own shared memory, where every process with the buffer sees it. The
 * allocator reserves one more page per buffer for it (patch_alloc.py).
 */
typedef __UINT8_TYPE__ u8;
typedef __UINT32_TYPE__ u32;
typedef __INT32_TYPE__ i32;
typedef __INT64_TYPE__ i64;
typedef __UINT64_TYPE__ u64;
typedef __SIZE_TYPE__ size_t;

struct native_handle { i32 version, num_fds, num_ints, data[]; };
typedef const struct native_handle *handle_t;
struct metadata_type { const char *name; i64 value; };
struct description { struct metadata_type type; const char *text; _Bool can_get, can_set; u8 reserved[32]; };
typedef void (*dump_fn)(void *ctx, struct metadata_type type, const void *data, size_t size);

/* AIMapper with AIMapperV5, from android/hardware/graphics/mapper/IMapper.h */
struct mapper {
	u32 version;
	void *import, *free, *transport_size, *lock, *unlock, *flush, *reread;
	i32 (*get)(handle_t, struct metadata_type, void *, size_t);
	i32 (*get_standard)(handle_t, i64, void *, size_t);
	i32 (*set)(handle_t, struct metadata_type, const void *, size_t);
	i32 (*set_standard)(handle_t, i64, const void *, size_t);
	i32 (*list)(const struct description **, size_t *);
	i32 (*dump)(handle_t, dump_fn, void *);
	void *dump_all, *reserved_region;
};
_Static_assert(sizeof(struct mapper) == 128, "AIMapper");
_Static_assert(sizeof(struct description) == 64, "AIMapper_MetadataTypeDescription");

enum { BAD_BUFFER = 2, BAD_VALUE = 3, NO_RESOURCES = 5, UNSUPPORTED = 7 };
enum { BUFFER_ID = 1, SMPTE2094_50 = 24 };

extern void *dlopen(const char *, int), *dlsym(void *, const char *);
extern const char *dlerror(void);
extern int __android_log_print(int, const char *, const char *, ...);
extern int strcmp(const char *, const char *);
extern void *memcpy(void *, const void *, size_t);
#define LOGE(...) __android_log_print(6, "mapper50", __VA_ARGS__)

#ifndef ORIGINAL
#define ORIGINAL "/vendor/lib64/hw/mapper.mediatek-base.so"
#endif

/* where the original's imported handle keeps its shared memory */
#define ATTR_SIZE	240
#define RESERVED_SIZE	248
#define ATTR_BASE	296
#define OWN_ATTRS	6480		/* shared_metadata_size() */
#define PAGE		4096

struct area {
	u32 magic, seq, size, unused;
	u8 data[PAGE - 16];
};
_Static_assert(sizeof(struct area) == PAGE, "area");
#define MAGIC 0x30353432		/* "2450" */

static const char standard[] = "android.hardware.graphics.common.StandardMetadataType";
static struct mapper *base, table;
static struct description types[64];
static size_t num_types;

/* 0 if the buffer has room for the metadata, else the original's error */
static i32 find(handle_t h, struct area **out)
{
	const u8 *raw = (const u8 *)h;
	u64 id, size, reserved, addr;
	i32 ret = base->get_standard(h, BUFFER_ID, &id, sizeof(id));

	*out = 0;
	if (ret < 0)			/* not a buffer this process imported */
		return ret;
	memcpy(&size, raw + ATTR_SIZE, 8);
	memcpy(&reserved, raw + RESERVED_SIZE, 8);
	memcpy(&addr, raw + ATTR_BASE, 8);
	if (addr && !(addr % PAGE) && size - reserved == OWN_ATTRS + PAGE)
		*out = (struct area *)(addr + size - PAGE);
	return 0;
}

static i32 get50(handle_t h, void *dst, size_t len)
{
	struct area *a;
	i32 ret = find(h, &a), size;
	int tries;

	if (ret || !a)
		return ret;		/* 0: a buffer without it has none set */
	for (tries = 0; tries < 1000; tries++) {
		u32 seq = __atomic_load_n(&a->seq, __ATOMIC_ACQUIRE);

		if (seq & 1)
			continue;
		size = __atomic_load_n(&a->magic, __ATOMIC_RELAXED) == MAGIC ?
			__atomic_load_n(&a->size, __ATOMIC_RELAXED) : 0;
		if ((u32)size > sizeof(a->data))
			return 0;
		if (dst && (size_t)size <= len)
			memcpy(dst, a->data, size);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&a->seq, __ATOMIC_RELAXED) == seq)
			return size;
	}
	return 0;
}

static i32 set50(handle_t h, const void *src, size_t len)
{
	struct area *a;
	i32 ret = find(h, &a);
	u32 seq;
	int tries;

	if (ret)
		return -ret;
	if (len && !src)
		return BAD_VALUE;
	if (!a)
		return len ? UNSUPPORTED : 0;
	if (len > sizeof(a->data))
		return NO_RESOURCES;
	for (tries = 0;; tries++) {
		seq = __atomic_load_n(&a->seq, __ATOMIC_RELAXED);
		/* a writer that died in the middle must not lock the others out */
		if ((seq & 1) && tries < 100000)
			continue;
		if (__atomic_compare_exchange_n(&a->seq, &seq, (seq | 1) + (seq & 1) * 2, 0,
						__ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
			break;
	}
	seq = (seq | 1) + (seq & 1) * 2;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	if (len)
		memcpy(a->data, src, len);
	a->size = len;
	__atomic_store_n(&a->magic, MAGIC, __ATOMIC_RELAXED);
	__atomic_store_n(&a->seq, seq + 1, __ATOMIC_RELEASE);
	return 0;
}

static _Bool is50(struct metadata_type t)
{
	return t.value == SMPTE2094_50 && t.name && !strcmp(t.name, standard);
}

static i32 get(handle_t h, struct metadata_type t, void *dst, size_t len)
{
	return is50(t) ? get50(h, dst, len) : base->get(h, t, dst, len);
}

static i32 get_standard(handle_t h, i64 t, void *dst, size_t len)
{
	return t == SMPTE2094_50 ? get50(h, dst, len) : base->get_standard(h, t, dst, len);
}

static i32 set(handle_t h, struct metadata_type t, const void *src, size_t len)
{
	return is50(t) ? set50(h, src, len) : base->set(h, t, src, len);
}

static i32 set_standard(handle_t h, i64 t, const void *src, size_t len)
{
	return t == SMPTE2094_50 ? set50(h, src, len) : base->set_standard(h, t, src, len);
}

static i32 list(const struct description **out, size_t *num)
{
	if (!num_types)
		return base->list(out, num);
	*out = types;
	*num = num_types;
	return 0;
}

static i32 dump(handle_t h, dump_fn fn, void *ctx)
{
	i32 ret = base->dump(h, fn, ctx), size;
	u8 buf[PAGE];

	if (ret)
		return ret;
	size = get50(h, buf, sizeof(buf));
	if (size > 0)
		fn(ctx, (struct metadata_type){ standard, SMPTE2094_50 }, buf, size);
	return 0;
}

__attribute__((visibility("default"))) const u32 ANDROID_HAL_MAPPER_VERSION = 5;

static u32 once;
__attribute__((visibility("default"))) i32 AIMapper_loadIMapper(struct mapper **out)
{
	i32 (*load)(struct mapper **);
	const struct description *d;
	u32 state = 0;
	size_t n, i;
	void *lib;

	/* 0 not loaded, 1 loading, 2 ready */
	if (!__atomic_compare_exchange_n(&once, &state, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) {
		while (state == 1)
			state = __atomic_load_n(&once, __ATOMIC_ACQUIRE);
		*out = &table;
		return state == 2 ? 0 : UNSUPPORTED;
	}
	lib = dlopen(ORIGINAL, 2 /* RTLD_NOW */);
	load = lib ? (i32 (*)(struct mapper **))dlsym(lib, "AIMapper_loadIMapper") : 0;
	if (!load || load(&base) || !base) {
		LOGE("no original mapper: %s", lib ? "wrong library" : dlerror());
		__atomic_store_n(&once, 3, __ATOMIC_RELEASE);
		return UNSUPPORTED;
	}
	table = *base;
	if (base->version == 5) {
		table.get = get;
		table.get_standard = get_standard;
		table.set = set;
		table.set_standard = set_standard;
		table.list = list;
		table.dump = dump;
		if (!base->list(&d, &n) && n < sizeof(types) / sizeof(types[0])) {
			for (i = 0; i < n; i++)
				types[i] = d[i];
			types[n].type = (struct metadata_type){ standard, SMPTE2094_50 };
			types[n].text = "SMPTE ST 2094-50 dynamic metadata";
			types[n].can_get = types[n].can_set = 1;
			num_types = n + 1;
		}
	}
	__atomic_store_n(&once, 2, __ATOMIC_RELEASE);
	*out = &table;
	return 0;
}
