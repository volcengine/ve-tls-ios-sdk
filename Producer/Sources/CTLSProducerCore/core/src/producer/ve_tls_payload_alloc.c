#include "ve_tls_payload_alloc.h"
#include "../ve_tls_alloc_internal.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(VE_TLS_PAYLOAD_HAVE_MMAP)
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define VE_TLS_PAYLOAD_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(VE_TLS_PAYLOAD_ASAN)
#include <sanitizer/asan_interface.h>
#define VE_TLS_PAYLOAD_POISON(p, n) __asan_poison_memory_region(p, n)
#define VE_TLS_PAYLOAD_UNPOISON(p, n) __asan_unpoison_memory_region(p, n)
#else
#define VE_TLS_PAYLOAD_POISON(p, n) ((void)0)
#define VE_TLS_PAYLOAD_UNPOISON(p, n) ((void)0)
#endif
#endif

#define VE_TLS_PAYLOAD_MAGIC UINT32_C(0x56545041)
#define VE_TLS_PAYLOAD_ALIGNMENT 16u

typedef enum {
    VE_TLS_PAYLOAD_SLAB,
    VE_TLS_PAYLOAD_LARGE,
    VE_TLS_PAYLOAD_FALLBACK
} ve_tls_payload_kind;

typedef struct ve_tls_payload_chunk ve_tls_payload_chunk;
typedef struct ve_tls_payload_header ve_tls_payload_header;

struct ve_tls_payload_header {
    _Alignas(VE_TLS_PAYLOAD_ALIGNMENT) uint32_t magic;
    ve_tls_payload_kind kind;
    size_t req_size;
    size_t usable_size;
    union {
        ve_tls_payload_chunk * chunk;
        ve_tls_payload_header * next_free;
        struct {
            void * base;
            void (*free_fn)(void *, void *);
            void * user_data;
        } heap;
    } origin;
};

static atomic_size_t g_active_blocks;
static atomic_size_t g_fallback_allocations;

#if defined(VE_TLS_PAYLOAD_HAVE_MMAP)

#define VE_TLS_PAYLOAD_CHUNK_SIZE (512u * 1024u)
#define VE_TLS_PAYLOAD_MIN_SLOT 512u
#define VE_TLS_PAYLOAD_CLASSES 9u

struct ve_tls_payload_chunk {
    _Alignas(VE_TLS_PAYLOAD_ALIGNMENT) size_t used;
    size_t capacity;
    size_t next_slot;
    size_t class_index;
    ve_tls_payload_header * free_slots;
    ve_tls_payload_chunk * prev;
    ve_tls_payload_chunk * next;
};

typedef struct {
    ve_tls_payload_chunk * available; /* Partially occupied chunks with free slots. */
    ve_tls_payload_chunk * idle;
} ve_tls_payload_class;

static pthread_mutex_t g_arena_mutex = PTHREAD_MUTEX_INITIALIZER;
static ve_tls_payload_class g_classes[VE_TLS_PAYLOAD_CLASSES];
static atomic_size_t g_mapped_chunks;
static atomic_size_t g_mapped_bytes;

static void * ve_tls_payload_map(size_t size) {
    void * p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    atomic_fetch_add_explicit(&g_mapped_chunks, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_mapped_bytes, size, memory_order_relaxed);
    return p;
}

static void ve_tls_payload_unmap(void * p, size_t size) {
    VE_TLS_PAYLOAD_UNPOISON(p, size);
    if (munmap(p, size) != 0) abort();
    atomic_fetch_sub_explicit(&g_mapped_chunks, 1, memory_order_relaxed);
    atomic_fetch_sub_explicit(&g_mapped_bytes, size, memory_order_relaxed);
}

static void ve_tls_payload_link(ve_tls_payload_class * cls, ve_tls_payload_chunk * chunk) {
    chunk->prev = NULL;
    chunk->next = cls->available;
    if (chunk->next) chunk->next->prev = chunk;
    cls->available = chunk;
}

static void ve_tls_payload_unlink(ve_tls_payload_class * cls, ve_tls_payload_chunk * chunk) {
    if (chunk->prev) chunk->prev->next = chunk->next;
    else cls->available = chunk->next;
    if (chunk->next) chunk->next->prev = chunk->prev;
}

static ve_tls_payload_header * ve_tls_payload_take_slot(size_t index, size_t slot_size) {
    ve_tls_payload_class * cls = &g_classes[index];
    pthread_mutex_lock(&g_arena_mutex);
    ve_tls_payload_chunk * chunk = cls->available;
    if (!chunk) {
        chunk = cls->idle;
        cls->idle = NULL;
        if (!chunk) {
            pthread_mutex_unlock(&g_arena_mutex);
            chunk = ve_tls_payload_map(VE_TLS_PAYLOAD_CHUNK_SIZE);
            if (!chunk) return NULL;
            chunk->class_index = index;
            chunk->capacity = (VE_TLS_PAYLOAD_CHUNK_SIZE - sizeof(*chunk)) / slot_size;
            pthread_mutex_lock(&g_arena_mutex);
        }
        ve_tls_payload_link(cls, chunk);
    }
    ve_tls_payload_header * block = chunk->free_slots;
    if (block) {
        chunk->free_slots = block->origin.next_free;
    } else {
        unsigned char * first = (unsigned char *)(chunk + 1);
        block = (ve_tls_payload_header *)(first + chunk->next_slot++ * slot_size);
    }
    if (++chunk->used == chunk->capacity) ve_tls_payload_unlink(cls, chunk);
    pthread_mutex_unlock(&g_arena_mutex);

    block->origin.chunk = chunk;
    block->usable_size = slot_size - sizeof(*block);
    block->kind = VE_TLS_PAYLOAD_SLAB;
    return block;
}

static ve_tls_payload_header * ve_tls_payload_arena_alloc(size_t total) {
    size_t slot_size = VE_TLS_PAYLOAD_MIN_SLOT;
    for (size_t index = 0; index < VE_TLS_PAYLOAD_CLASSES; ++index, slot_size *= 2) {
        if (total <= slot_size) return ve_tls_payload_take_slot(index, slot_size);
    }

    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || total > SIZE_MAX - ((size_t)page - 1)) return NULL;
    size_t mapped = (total + (size_t)page - 1) / (size_t)page * (size_t)page;
    ve_tls_payload_header * block = ve_tls_payload_map(mapped);
    if (!block) return NULL;
    block->usable_size = mapped - sizeof(*block);
    block->kind = VE_TLS_PAYLOAD_LARGE;
    return block;
}

static void ve_tls_payload_return_slot(ve_tls_payload_header * block) {
    VE_TLS_PAYLOAD_POISON(block + 1, block->usable_size);
    ve_tls_payload_chunk * chunk = block->origin.chunk;
    ve_tls_payload_class * cls = &g_classes[chunk->class_index];
    pthread_mutex_lock(&g_arena_mutex);
    int was_full = chunk->used == chunk->capacity;
    block->origin.next_free = chunk->free_slots;
    chunk->free_slots = block;
    if (--chunk->used == 0) {
        if (!was_full) ve_tls_payload_unlink(cls, chunk);
        if (!cls->idle) {
            cls->idle = chunk;
            chunk = NULL;
        }
    } else {
        if (was_full) ve_tls_payload_link(cls, chunk);
        chunk = NULL;
    }
    pthread_mutex_unlock(&g_arena_mutex);
    if (chunk) ve_tls_payload_unmap(chunk, VE_TLS_PAYLOAD_CHUNK_SIZE);
}

#endif

static ve_tls_payload_header * ve_tls_payload_heap_alloc(
    const ve_tls_alloc_hooks * hooks, size_t size, size_t total, int resize
) {
    if (total > SIZE_MAX - (VE_TLS_PAYLOAD_ALIGNMENT - 1)) return NULL;
    void * base = ve_tls_alloc_payload_heap(hooks, total + VE_TLS_PAYLOAD_ALIGNMENT - 1, resize);
    if (!base) return NULL;
    size_t align = (-(uintptr_t)base) & (VE_TLS_PAYLOAD_ALIGNMENT - 1);
    ve_tls_payload_header * block = (void *)((unsigned char *)base + align);
    block->kind = VE_TLS_PAYLOAD_FALLBACK;
    block->usable_size = size;
    block->origin.heap.base = base;
    block->origin.heap.free_fn = hooks->free_fn;
    block->origin.heap.user_data = hooks->user_data;
    atomic_fetch_add_explicit(&g_fallback_allocations, 1, memory_order_relaxed);
    return block;
}

static void * ve_tls_payload_alloc(size_t size, int resize) {
    if (size == 0 || size > SIZE_MAX - sizeof(ve_tls_payload_header)) return NULL;
    size_t total = size + sizeof(ve_tls_payload_header);
    ve_tls_alloc_hooks hooks;
    int use_arena = ve_tls_alloc_payload_snapshot(&hooks);
    ve_tls_payload_header * block;
#if defined(VE_TLS_PAYLOAD_HAVE_MMAP)
    if (use_arena) block = ve_tls_payload_arena_alloc(total);
    else
#else
    (void)use_arena;
#endif
        block = ve_tls_payload_heap_alloc(&hooks, size, total, resize);
    if (!block) return NULL;
    block->magic = VE_TLS_PAYLOAD_MAGIC;
    block->req_size = size;
#if defined(VE_TLS_PAYLOAD_HAVE_MMAP)
    if (block->kind != VE_TLS_PAYLOAD_FALLBACK) {
        VE_TLS_PAYLOAD_UNPOISON(block + 1, size);
        VE_TLS_PAYLOAD_POISON((unsigned char *)(block + 1) + size, block->usable_size - size);
    }
#endif
    atomic_fetch_add_explicit(&g_active_blocks, 1, memory_order_relaxed);
    return block + 1;
}

static ve_tls_payload_header * ve_tls_payload_get_header(void * ptr) {
    ve_tls_payload_header * block = (ve_tls_payload_header *)ptr - 1;
    if (block->magic != VE_TLS_PAYLOAD_MAGIC) abort();
    return block;
}

void * ve_tls_payload_malloc(size_t size) {
    return ve_tls_payload_alloc(size, 0);
}

void * ve_tls_payload_realloc(void * ptr, size_t size) {
    if (!ptr) return ve_tls_payload_malloc(size);
    if (size == 0) {
        ve_tls_payload_free(ptr);
        return NULL;
    }
    ve_tls_payload_header * block = ve_tls_payload_get_header(ptr);
    ve_tls_alloc_hooks hooks;
    int use_arena = ve_tls_alloc_payload_snapshot(&hooks);
    if (use_arena && size <= block->usable_size) {
#if defined(VE_TLS_PAYLOAD_HAVE_MMAP)
        if (block->kind != VE_TLS_PAYLOAD_FALLBACK) {
            VE_TLS_PAYLOAD_UNPOISON(ptr, size);
            VE_TLS_PAYLOAD_POISON((unsigned char *)ptr + size, block->usable_size - size);
        }
#endif
        block->req_size = size;
        return ptr;
    }
    void * replacement = ve_tls_payload_alloc(size, 1);
    if (!replacement) return NULL;
    size_t copy_len = block->req_size < size ? block->req_size : size;
    memcpy(replacement, ptr, copy_len);
    ve_tls_payload_free(ptr);
    return replacement;
}

void ve_tls_payload_free(void * ptr) {
    if (!ptr) return;
    ve_tls_payload_header * block = ve_tls_payload_get_header(ptr);
    block->magic = 0;
    switch (block->kind) {
#if defined(VE_TLS_PAYLOAD_HAVE_MMAP)
    case VE_TLS_PAYLOAD_SLAB:
        ve_tls_payload_return_slot(block);
        break;
    case VE_TLS_PAYLOAD_LARGE:
        ve_tls_payload_unmap(block, block->usable_size + sizeof(*block));
        break;
#endif
    case VE_TLS_PAYLOAD_FALLBACK:
        block->origin.heap.free_fn(block->origin.heap.base, block->origin.heap.user_data);
        break;
    default:
        abort();
    }
    atomic_fetch_sub_explicit(&g_active_blocks, 1, memory_order_relaxed);
}

size_t ve_tls_payload_alloc_size(const void * ptr) {
    if (!ptr) return 0;
    const ve_tls_payload_header * block = (const ve_tls_payload_header *)ptr - 1;
    if (block->magic != VE_TLS_PAYLOAD_MAGIC) abort();
    return block->req_size;
}

void ve_tls_payload_trim_idle(void) {
#if defined(VE_TLS_PAYLOAD_HAVE_MMAP)
    ve_tls_payload_chunk * idle[VE_TLS_PAYLOAD_CLASSES];
    pthread_mutex_lock(&g_arena_mutex);
    for (size_t i = 0; i < VE_TLS_PAYLOAD_CLASSES; ++i) {
        idle[i] = g_classes[i].idle;
        g_classes[i].idle = NULL;
    }
    pthread_mutex_unlock(&g_arena_mutex);
    for (size_t i = 0; i < VE_TLS_PAYLOAD_CLASSES; ++i) {
        if (idle[i]) ve_tls_payload_unmap(idle[i], VE_TLS_PAYLOAD_CHUNK_SIZE);
    }
#endif
}

void ve_tls_payload_alloc_stats(ve_tls_payload_stats * out) {
    out->active_blocks = atomic_load_explicit(&g_active_blocks, memory_order_relaxed);
    out->fallback_allocations = atomic_load_explicit(&g_fallback_allocations, memory_order_relaxed);
#if defined(VE_TLS_PAYLOAD_HAVE_MMAP)
    out->mapped_chunks = atomic_load_explicit(&g_mapped_chunks, memory_order_relaxed);
    out->mapped_bytes = atomic_load_explicit(&g_mapped_bytes, memory_order_relaxed);
#else
    out->mapped_chunks = 0;
    out->mapped_bytes = 0;
#endif
}
