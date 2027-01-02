#ifndef _GNU_SOURCE
#define _GNU_SOURCE  // PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP (Step 18 W7)
#endif
#include <stdbool.h>
#ifndef WB_NO_COLLECTOR
// Step 18 W7: threads (a language's tasks) are made through the collector,
// so it scans their stacks.
#define GC_THREADS
#include <gc/gc.h>
#endif
#include <pthread.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
  WB_TAG_INT = 0,
  WB_TAG_BOOL = 1,
  WB_TAG_STR = 2,
  WB_TAG_LIST = 3,
  WB_TAG_OBJ = 4,
};

typedef void (*WbEmitSinkFn)(const char *data, size_t len);
static WbEmitSinkFn g_wb_emit_sink = NULL;
static int g_wb_stdout_dirty = 0;

void _CG_wb_set_emit_sink(WbEmitSinkFn fn) { g_wb_emit_sink = fn; }

// Step 18 W7: one print at a time (threads print whole values); recursive,
// so a printer that prints still works (each call saves the prior emit sink
// on its caller's stack). Released by `_CG_wb_print_end`.
static pthread_mutex_t wb_print_lock;
static pthread_once_t wb_print_lock_once = PTHREAD_ONCE_INIT;
static void wb_print_lock_init(void) {
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&wb_print_lock, &attr);
  pthread_mutexattr_destroy(&attr);
}
void *_CG_wb_print_begin(void) {
  pthread_once(&wb_print_lock_once, wb_print_lock_init);
  pthread_mutex_lock(&wb_print_lock);
  void *saved = (void *)(uintptr_t)g_wb_emit_sink;
  g_wb_emit_sink = NULL;
  return saved;
}

int64_t _CG_wb_print_end(void *saved, int64_t nl) {
  g_wb_emit_sink = (WbEmitSinkFn)(uintptr_t)saved;
  if (nl) {
    putchar('\n');
    g_wb_stdout_dirty = 0;
  } else {
    g_wb_stdout_dirty = 1;
  }
  fflush(stdout);
  pthread_mutex_unlock(&wb_print_lock);
  return 0;
}

// Emits a 0x01 marker to the JIT result pipe (or a newline to stdout in AOT)
// when prior print() calls left stdout without a trailing newline.
void _CG_wb_emit_dirty_marker(void) {
  if (!g_wb_stdout_dirty) return;
  g_wb_stdout_dirty = 0;
  if (g_wb_emit_sink) {
    g_wb_emit_sink("\x01", 1);
  } else {
    putchar('\n');
    fflush(stdout);
  }
}

static void wb_emit_bytes(const char *data, size_t len) {
  if (!data || len == 0) return;
  if (g_wb_emit_sink) {
    g_wb_emit_sink(data, len);
  } else {
    fwrite(data, 1, len, stdout);
  }
}

void _CG_wb_emit_str_unquoted(const char *s) {
  if (s) wb_emit_bytes(s, strlen(s));
}

static void wb_emit_cstr(const char *s) {
  if (s) wb_emit_bytes(s, strlen(s));
}

// ---------------------------------------------------------------------------
// Memory (Step 19). A program allocates through `_CG_wb_alloc(size, kind)`
// (code generation's allocator, IFA's `ifa_cg_set_allocator`) and the
// runtime's own `wb_alloc`, and frees through `_CG_wb_free`. With the
// collector (the default) that is Boehm's heap; a program of a language
// that declares `no collector;` uses calloc and free: a built one links
// this file compiled with WB_NO_COLLECTOR (liblangwb_rt_nc.a, no libgc),
// and one run by the JIT (in langwb's process, whose heap is Boehm's) has
// `_CG_wb_no_collector` set by langwb.
#ifdef WB_NO_COLLECTOR
#define WB_NC 1
#else
int _CG_wb_no_collector = 0;
#define WB_NC _CG_wb_no_collector
#endif

// The kinds an allocation is counted by: IFA's (ifa.h, IFAAllocKind), then
// the runtime's.
enum { WB_KINDS = 9 };
static const char *wb_kind_names[WB_KINDS] = {"other",   "closure", "clone",  "record", "partial",
                                              "global",  "coro",    "cons",   "string"};
enum { WB_KIND_GLOBAL = 5, WB_KIND_CONS = 7, WB_KIND_STRING = 8 };

// The runtime's own tables (never the program's objects): uncollectable
// with the collector, so it scans what they hold.
static void *wb_table_alloc(size_t n) {
#ifdef WB_NO_COLLECTOR
  return calloc(1, n);
#else
  void *p = GC_MALLOC_UNCOLLECTABLE(n);
  memset(p, 0, n);
  return p;
#endif
}
static void wb_table_free(void *p) {
#ifdef WB_NO_COLLECTOR
  free(p);
#else
  if (p) GC_FREE(p);
#endif
}

// The blocks a program without a collector has (address -> size and kind),
// so `_CG_wb_free` frees only a block's start (not a constant, a global or
// a stack object) and the stats know each block's kind. Kept with the
// collector too while counting (`LANGWB_ALLOC_STATS=1`).
typedef int64_t (*wb_drop_fn)(void *);
typedef struct {
  void *p;  // 0 empty, 1 removed
  uint32_t size;
  uint32_t kind;
  uint64_t extra;      // holders beyond the first (Step 19 M3: `_CG_wb_retain`)
  wb_drop_fn drop_fn;  // its drop function, if it isn't its kind's
} wb_block;
// The table is in parts, each with its own lock, by the block's address: tasks
// on threads rarely wait for each other's (with one lock, four that only made
// and freed closures took 15 times as long as one after another).
#define WB_PARTS_LOG2 6
#define WB_PARTS (1 << WB_PARTS_LOG2)
typedef struct {
  wb_block *blocks;
  size_t cap, used;
  pthread_mutex_t lock;
} __attribute__((aligned(64))) wb_part;
static wb_part wb_parts[WB_PARTS] = {[0 ... WB_PARTS - 1] = {.lock = PTHREAD_MUTEX_INITIALIZER}};
static inline uint64_t wb_block_hash(void *p) { return (uint64_t)(uintptr_t)p * 0x9E3779B97F4A7C15ull; }
static inline wb_part *wb_part_of(void *p) { return &wb_parts[wb_block_hash(p) >> (64 - WB_PARTS_LOG2)]; }
// Whether the part has any block (read without its lock, to skip it: a block
// handed to another thread was added before that).
static inline int wb_part_empty(wb_part *t) { return !__atomic_load_n(&t->cap, __ATOMIC_RELAXED); }
// A part is locked once a program has started a thread (`_CG_wb_spawn`
// sets this before it starts one): before that, nothing can race on it,
// and every allocation and free skips the lock (Step 19 M5).
static int wb_threaded;
static inline void wb_part_take(wb_part *t) {
  if (__atomic_load_n(&wb_threaded, __ATOMIC_ACQUIRE)) pthread_mutex_lock(&t->lock);
}
static inline void wb_part_give(wb_part *t) {
  if (__atomic_load_n(&wb_threaded, __ATOMIC_ACQUIRE)) pthread_mutex_unlock(&t->lock);
}
static int wb_counting;  // LANGWB_ALLOC_STATS=1 in a built program
static uint64_t wb_kind_n[WB_KINDS], wb_kind_bytes[WB_KINDS], wb_kind_freed[WB_KINDS],
    wb_kind_freed_n[WB_KINDS];
static uint64_t wb_freed_bytes, wb_freed_blocks;
static uint64_t wb_freed_twice;  // counted with the collector only
#define WB_REMOVED ((void *)1)
static size_t wb_block_slot(wb_part *t, void *p) {
  size_t h = (size_t)(wb_block_hash(p) >> 20) & (t->cap - 1);
  size_t tomb = (size_t)-1;
  while (t->blocks[h].p && t->blocks[h].p != p) {
    if (t->blocks[h].p == WB_REMOVED && tomb == (size_t)-1) tomb = h;
    h = (h + 1) & (t->cap - 1);
  }
  return t->blocks[h].p == p || tomb == (size_t)-1 ? h : tomb;
}
// `p`'s entry in its part `t` (held), or 0.
static wb_block *wb_block_in(wb_part *t, void *p) {
  if (!t->cap) return NULL;
  wb_block *b = &t->blocks[wb_block_slot(t, p)];
  return b->p == p ? b : NULL;
}
// (The part held.)
static wb_block *wb_blocks_add_held(wb_part *t, void *p, size_t size, int kind) {
  // (`used` counts entries and tombstones: a rehash drops the
  // tombstones, and sizes the part to the live entries, Step 19 M5.)
  if ((t->used + 1) * 2 > t->cap) {
    wb_block *old = t->blocks;
    size_t old_cap = t->cap, live = 0, cap = 256;
    for (size_t i = 0; i < old_cap; ++i)
      if (old[i].p && old[i].p != WB_REMOVED) ++live;
    while (cap < (live + 1) * 4) cap *= 2;
    t->blocks = (wb_block *)calloc(cap, sizeof(wb_block));
    __atomic_store_n(&t->cap, cap, __ATOMIC_RELAXED);
    t->used = 0;
    for (size_t i = 0; i < old_cap; ++i)
      if (old[i].p && old[i].p != WB_REMOVED) {
        t->blocks[wb_block_slot(t, old[i].p)] = old[i];
        ++t->used;
      }
    free(old);
  }
  wb_block *b = &t->blocks[wb_block_slot(t, p)];
  if (!b->p) ++t->used;
  b->p = p;
  b->size = (uint32_t)size;
  b->kind = (uint32_t)kind;
  b->extra = 0;
  b->drop_fn = NULL;
  return b;
}
static void wb_blocks_add(void *p, size_t size, int kind) {
  wb_part *t = wb_part_of(p);
  wb_part_take(t);
  wb_blocks_add_held(t, p, size, kind);
  wb_part_give(t);
}
// The block that starts at `p` is being freed: its size, and kind, and
// its entry removed; 0 if it has none, or if it is a global's (left as
// it is: a global lives to the end). One lookup (Step 19 M5).
static size_t wb_blocks_take(void *p, int *kind, int *global) {
  *global = 0;
  wb_part *t = wb_part_of(p);
  if (!p || wb_part_empty(t)) return 0;
  size_t size = 0;
  wb_part_take(t);
  wb_block *b = wb_block_in(t, p);
  if (b) {
    *kind = (int)b->kind;
    if (*kind == WB_KIND_GLOBAL) {
      *global = 1;
    } else {
      size = b->size ? b->size : 1;
      b->p = WB_REMOVED;
    }
  }
  wb_part_give(t);
  return size;
}
// The size of the block that starts at `p` (0: none); `take` removes it.
static size_t wb_blocks_find(void *p, int take, int *kind) {
  wb_part *t = wb_part_of(p);
  if (!p || wb_part_empty(t)) return 0;
  size_t size = 0;
  wb_part_take(t);
  wb_block *b = wb_block_in(t, p);
  if (b) {
    size = b->size ? b->size : 1;
    if (kind) *kind = (int)b->kind;
    if (take) b->p = WB_REMOVED;
  }
  wb_part_give(t);
  return size;
}

static void *wb_alloc_kind(size_t size, int kind, int atomic) {
  void *p;
  if (WB_NC) {
    p = calloc(1, size ? size : 1);
  } else {
#ifndef WB_NO_COLLECTOR
    p = atomic ? GC_MALLOC_ATOMIC(size) : GC_MALLOC(size);
    if (atomic && p) memset(p, 0, size);
#else
    (void)atomic;
    p = NULL;
#endif
  }
  if (!p) {
    fprintf(stderr, "out of memory (%zu bytes)\n", size);
    abort();
  }
  if (kind < 0 || kind >= WB_KINDS) kind = 0;
  // (A global's object, a nullary constant's among them, is in the table
  // with the collector too: `_CG_wb_free` never frees one. Step 19 M5.)
  if (WB_NC || wb_counting || kind == WB_KIND_GLOBAL) wb_blocks_add(p, size, kind);
  if (wb_counting) {
    __atomic_fetch_add(&wb_kind_n[kind], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&wb_kind_bytes[kind], size, __ATOMIC_RELAXED);
  }
  return p;
}
// Code generation's allocator: zeroed, as GC_malloc's.
void *_CG_wb_alloc(int64_t size, int64_t kind) { return wb_alloc_kind((size_t)size, (int)kind, 0); }
static void *wb_alloc(size_t size, int kind) { return wb_alloc_kind(size, kind, 0); }
static void *wb_alloc_atomic(size_t size, int kind) { return wb_alloc_kind(size, kind, 1); }

// The size of the heap block that starts at `p`, or 0 (a constant, a
// global's static, a stack object, or inside a block).
static size_t wb_block_size(void *p) {
  if (!p) return 0;
  if (WB_NC) return wb_blocks_find(p, 0, NULL);
#ifndef WB_NO_COLLECTOR
  return GC_base(p) == p ? GC_size(p) : 0;
#else
  return 0;
#endif
}

// `LANGWB_ALLOC_STATS=1`: at exit, the bytes the program allocated and the
// bytes its drops freed (`_CG_wb_free`), on stderr, then the same by kind.
// With the collector off (Boehm's `GC_DONT_GC=1`), or with no collector,
// the rest is what the program leaks plus what is live at exit (globals,
// allocated once, are live to the end).
// Set by langwb itself: under the JIT a program shares langwb's heap (and
// compile-time code runs there too), so only a built program reports.
int _CG_wb_hosted = 0;
#ifndef WB_NO_COLLECTOR
static unsigned long wb_gc_base;
#endif
static pid_t wb_stats_pid;
static void wb_alloc_stats(void) {
  if (getpid() != wb_stats_pid) return;
  uint64_t total = 0;
  for (int k = 0; k < WB_KINDS; ++k) total += wb_kind_bytes[k];
  unsigned long collections = 0;
#ifndef WB_NO_COLLECTOR
  if (!WB_NC) collections = (unsigned long)(GC_get_gc_no() - wb_gc_base);
#endif
  fprintf(stderr, "alloc bytes=%llu freed_by_drops=%llu (%llu blocks) not_freed=%llu collections=%lu\n",
          (unsigned long long)total, (unsigned long long)wb_freed_bytes,
          (unsigned long long)wb_freed_blocks,
          (unsigned long long)(total > wb_freed_bytes ? total - wb_freed_bytes : 0), collections);
  for (int k = 0; k < WB_KINDS; ++k) {
    if (!wb_kind_n[k]) continue;
    fprintf(stderr, "alloc %-7s blocks=%llu bytes=%llu freed=%llu (%llu blocks) not_freed=%llu\n", wb_kind_names[k],
            (unsigned long long)wb_kind_n[k], (unsigned long long)wb_kind_bytes[k],
            (unsigned long long)wb_kind_freed[k], (unsigned long long)wb_kind_freed_n[k],
            (unsigned long long)(wb_kind_bytes[k] > wb_kind_freed[k] ? wb_kind_bytes[k] - wb_kind_freed[k] : 0));
  }
  if (wb_freed_twice) fprintf(stderr, "alloc error   freed_twice=%llu\n", (unsigned long long)wb_freed_twice);
}
void _CG_gc_init(void) {
#ifndef WB_NO_COLLECTOR
  GC_INIT();
#endif
  const char *e = getenv("LANGWB_ALLOC_STATS");
  if (e && e[0] == '1' && !_CG_wb_hosted) {
    wb_counting = 1;
#ifndef WB_NO_COLLECTOR
    wb_gc_base = (unsigned long)GC_get_gc_no();
#endif
    wb_stats_pid = getpid();
    atexit(wb_alloc_stats);
  }
}
void _CG_set_argv(int argc, char **argv) {
  (void)argc;
  (void)argv;
}
void _CG_event_loop_run(void) {}

int64_t _CG_wb_pow_i64(int64_t base, int64_t exp) {
  if (exp < 0) return 0;
  uint64_t res = 1;
  uint64_t b = (uint64_t)base;
  uint64_t e = (uint64_t)exp;
  while (e > 0) {
    if (e & 1ULL) res *= b;
    e >>= 1;
    if (e > 0) b *= b;
  }
  return (int64_t)res;
}

typedef struct WbCons {
  int64_t elem_tag;
  int64_t head;
  struct WbCons *tail;
} WbCons;

int64_t _CG_wb_nil(void) { return 0; }

int64_t _CG_wb_cons_tagged(int64_t tag, int64_t h, int64_t t) {
  WbCons *c = (WbCons *)wb_alloc(sizeof(WbCons), WB_KIND_CONS);
  c->elem_tag = tag;
  c->head = h;
  c->tail = (WbCons *)(uintptr_t)t;
  return (int64_t)(uintptr_t)c;
}

int64_t _CG_wb_cons(int64_t h, int64_t t) { return _CG_wb_cons_tagged(WB_TAG_INT, h, t); }

static const char *wb_tag_name(int64_t tag) {
  switch (tag) {
    case WB_TAG_INT: return "int64";
    case WB_TAG_BOOL: return "bool";
    case WB_TAG_STR: return "string";
    case WB_TAG_LIST: return "list";
    case WB_TAG_OBJ: return "object";
    default: return "unknown";
  }
}

// How the runtime stops a program (Step 23): `langwb: <msg>`, status 1. In a
// macro or a check, which run inside the compiler, the hook takes it: the
// compiler reports it where the macro is used, and doesn't return here.
void (*_CG_wb_fail_hook)(const char *msg) = 0;
static void wb_fail(const char *msg) {
  if (_CG_wb_fail_hook) _CG_wb_fail_hook(msg);
  fprintf(stderr, "langwb: %s\n", msg);
  exit(1);
}
static void wb_empty_fail(const char *fn) {
  char msg[64];
  snprintf(msg, sizeof(msg), "%s of an empty list", fn);
  wb_fail(msg);
}

static void wb_tag_fail(const char *fn, int64_t expected, int64_t got) {
  char msg[128];
  snprintf(msg, sizeof(msg), "%s expected %s element, got %s", fn, wb_tag_name(expected), wb_tag_name(got));
  wb_fail(msg);
}

int64_t _CG_wb_head(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  if (!c) wb_empty_fail("head");
  if (c->elem_tag != WB_TAG_INT) wb_tag_fail("head", WB_TAG_INT, c->elem_tag);
  return c->head;
}

int64_t _CG_wb_head_tag(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  return c ? c->elem_tag : -1;
}

const char *_CG_wb_head_str(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  if (!c) wb_empty_fail("head_str");
  if (c->elem_tag != WB_TAG_STR) wb_tag_fail("head_str", WB_TAG_STR, c->elem_tag);
  return c->head ? (const char *)(uintptr_t)c->head : "";
}

int8_t _CG_wb_head_bool(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  if (!c) wb_empty_fail("head_bool");
  if (c->elem_tag != WB_TAG_BOOL) wb_tag_fail("head_bool", WB_TAG_BOOL, c->elem_tag);
  return c->head != 0 ? 1 : 0;
}

int64_t _CG_wb_head_list(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  if (!c) wb_empty_fail("head_list");
  if (c->elem_tag != WB_TAG_LIST) wb_tag_fail("head_list", WB_TAG_LIST, c->elem_tag);
  return c->head;
}

int64_t _CG_wb_tail(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  if (!c) wb_empty_fail("tail");
  return (int64_t)(uintptr_t)c->tail;
}

int64_t _CG_wb_is_nil(int64_t xs) { return xs == 0 ? 1 : 0; }

int64_t _CG_wb_list_len(int64_t xs) {
  int64_t n = 0;
  for (WbCons *c = (WbCons *)(uintptr_t)xs; c; c = c->tail) ++n;
  return n;
}

int64_t _CG_wb_match_fail(void) {
  wb_fail("no pattern matched the value");
  return 0;
}

void _CG_wb_emit_i64(int64_t v) {
  char buf[32];
  int n = snprintf(buf, sizeof(buf), "%lld", (long long)v);
  if (n > 0) wb_emit_bytes(buf, (size_t)n);
}

void _CG_wb_emit_bool(int8_t v) { wb_emit_cstr(v ? "true" : "false"); }

// A float64 as the shortest text that reads back as the same double, always
// with a `.` or an exponent so it reads as a float: positional between 1e-4
// and 1e16 (`1000.0`, `0.30000000000000004`), exponential outside (`1e-05`).
void _CG_wb_emit_f64(double v) {
  char buf[64];
  if (isnan(v)) {
    wb_emit_cstr("nan");
    return;
  }
  if (isinf(v)) {
    wb_emit_cstr(v < 0 ? "-inf" : "inf");
    return;
  }
  int digits = 17;
  for (int p = 1; p <= 17; ++p) {
    snprintf(buf, sizeof(buf), "%.*e", p - 1, v);
    if (strtod(buf, NULL) == v) {
      digits = p;
      break;
    }
  }
  snprintf(buf, sizeof(buf), "%.*e", digits - 1, v);
  int exp10 = atoi(strchr(buf, 'e') + 1);
  if (v != 0.0 && (exp10 < -4 || exp10 >= 16)) {
    wb_emit_cstr(buf);
    return;
  }
  int decimals = digits - 1 - exp10;
  snprintf(buf, sizeof(buf), "%.*f", decimals > 0 ? decimals : 0, v);
  if (!strchr(buf, '.')) strcat(buf, ".0");
  wb_emit_cstr(buf);
}

void _CG_wb_emit_raw(const char *s) { wb_emit_cstr(s); }

// Objects whose printer is currently running (innermost last), so a value that
// reaches itself prints `<cycle>` instead of recursing forever, and absurdly
// deep (but acyclic) structures stop with `...`.
#define WB_PRINT_MAX_DEPTH 1000
static const void *g_wb_print_stack[WB_PRINT_MAX_DEPTH];
static int g_wb_print_depth = 0;

// 0: print it (pushed; call _CG_wb_print_exit after), 1: cycle, 2: too deep.
int32_t _CG_wb_print_enter(const void *obj) {
  for (int i = 0; i < g_wb_print_depth; ++i) {
    if (g_wb_print_stack[i] == obj) return 1;
  }
  if (g_wb_print_depth >= WB_PRINT_MAX_DEPTH) return 2;
  g_wb_print_stack[g_wb_print_depth++] = obj;
  return 0;
}

void _CG_wb_print_exit(void) {
  if (g_wb_print_depth > 0) --g_wb_print_depth;
}

void _CG_wb_emit_str(const char *s) {
  wb_emit_bytes("\"", 1);
  if (s) {
    for (const char *p = s; *p; ++p) {
      switch (*p) {
        case '"': wb_emit_bytes("\\\"", 2); break;
        case '\\': wb_emit_bytes("\\\\", 2); break;
        case '\n': wb_emit_bytes("\\n", 2); break;
        case '\r': wb_emit_bytes("\\r", 2); break;
        case '\t': wb_emit_bytes("\\t", 2); break;
        default: wb_emit_bytes(p, 1); break;
      }
    }
  }
  wb_emit_bytes("\"", 1);
}

void _CG_wb_emit_list(int64_t xs) {
  wb_emit_bytes("[", 1);
  int first = 1;
  for (WbCons *c = (WbCons *)(uintptr_t)xs; c; c = c->tail) {
    if (!first) wb_emit_bytes(", ", 2);
    first = 0;
    switch (c->elem_tag) {
      case WB_TAG_INT: _CG_wb_emit_i64(c->head); break;
      case WB_TAG_BOOL: _CG_wb_emit_bool((int8_t)(c->head != 0)); break;
      case WB_TAG_STR: _CG_wb_emit_str((const char *)(uintptr_t)c->head); break;
      case WB_TAG_LIST: _CG_wb_emit_list(c->head); break;
      default: _CG_wb_emit_raw("<val>"); break;
    }
  }
  wb_emit_bytes("]", 1);
}

// --- String primitives (GC-allocated) ----------------------------------------

const char *_CG_wb_str_concat(const char *a, const char *b) {
  size_t la = a ? strlen(a) : 0;
  size_t lb = b ? strlen(b) : 0;
  char *out = (char *)wb_alloc_atomic(la + lb + 1, WB_KIND_STRING);
  if (la > 0) memcpy(out, a, la);
  if (lb > 0) memcpy(out + la, b, lb);
  out[la + lb] = '\0';
  return out;
}

int64_t _CG_wb_str_len(const char *s) { return s ? (int64_t)strlen(s) : 0; }

int8_t _CG_wb_str_eq(const char *a, const char *b) {
  if (!a) a = "";
  if (!b) b = "";
  return strcmp(a, b) == 0 ? 1 : 0;
}

const char *_CG_wb_str_slice(const char *s, int64_t start, int64_t end) {
  size_t len = s ? strlen(s) : 0;
  if (start < 0) start = 0;
  if (end < 0) end = 0;
  if ((size_t)start > len) start = (int64_t)len;
  if ((size_t)end > len) end = (int64_t)len;
  if (end < start) end = start;
  size_t n = (size_t)(end - start);
  char *out = (char *)wb_alloc_atomic(n + 1, WB_KIND_STRING);
  if (n > 0) memcpy(out, s + start, n);
  out[n] = '\0';
  return out;
}

const char *_CG_wb_int_to_str(int64_t v) {
  char buf[32];
  int n = snprintf(buf, sizeof(buf), "%lld", (long long)v);
  if (n < 0) n = 0;
  char *out = (char *)wb_alloc_atomic((size_t)n + 1, WB_KIND_STRING);
  memcpy(out, buf, (size_t)n);
  out[n] = '\0';
  return out;
}

int64_t _CG_wb_str_to_int(const char *s) {
  if (!s) return 0;
  return (int64_t)strtoll(s, NULL, 10);
}

int64_t _CG_wb_str_index(const char *s, const char *needle, int64_t start) {
  if (!s || !needle) return -1;
  size_t slen = strlen(s);
  if (start < 0) start = 0;
  if ((size_t)start > slen) return -1;
  size_t nlen = strlen(needle);
  if (nlen == 0) return start;
  const char *found = strstr(s + start, needle);
  return found ? (int64_t)(found - s) : -1;
}

int64_t _CG_wb_str_split(const char *s, const char *sep) {
  if (!s || !*s) return 0;
  size_t slen = strlen(s);
  size_t sep_len = sep ? strlen(sep) : 0;
  if (sep_len == 0) {
    char *copy = (char *)wb_alloc_atomic(slen + 1, WB_KIND_STRING);
    memcpy(copy, s, slen + 1);
    return _CG_wb_cons_tagged(WB_TAG_STR, (int64_t)(uintptr_t)copy, 0);
  }
  WbCons *head = NULL;
  WbCons *tail = NULL;
  const char *cur = s;
  for (;;) {
    const char *hit = strstr(cur, sep);
    size_t part_len = hit ? (size_t)(hit - cur) : strlen(cur);
    char *part = (char *)wb_alloc_atomic(part_len + 1, WB_KIND_STRING);
    if (part_len > 0) memcpy(part, cur, part_len);
    part[part_len] = '\0';
    WbCons *cell = (WbCons *)wb_alloc(sizeof(WbCons), WB_KIND_CONS);
    cell->elem_tag = WB_TAG_STR;
    cell->head = (int64_t)(uintptr_t)part;
    cell->tail = NULL;
    if (!head) {
      head = tail = cell;
    } else {
      tail->tail = cell;
      tail = cell;
    }
    if (!hit) break;
    cur = hit + sep_len;
  }
  return (int64_t)(uintptr_t)head;
}

/* A C function with `bool` in its signature, for the tests of `prim`
 * signatures with `bool` (Step 14 C2): no standard C function has one. */
bool _CG_wb_test_bool_not(bool b) { return !b; }

// ---------------------------------------------------------------------------
// An object side table (Step 17 M4): an int64 state per heap object, by its
// address, for a language's run-time checks (Own's oracle: a value with a
// drop is live, then dropped, once). A language binds these with
// `prim ... c_call`. The table is uncollectable and holds its objects, so an
// address is never reused while it has a state (and `_CG_wb_free` keeps a
// block with a state: no collector, or an explicit free, can reuse it). Open addressing; a state
// of 0 is "none".
typedef struct {
  intptr_t key;
  int64_t val;
} wb_obj_slot;
static wb_obj_slot *wb_obj_slots;
static int64_t wb_obj_cap, wb_obj_used;
static pthread_mutex_t wb_obj_lock = PTHREAD_MUTEX_INITIALIZER;
static inline void wb_obj_take(void) {
  if (__atomic_load_n(&wb_threaded, __ATOMIC_ACQUIRE)) pthread_mutex_lock(&wb_obj_lock);
}
static inline void wb_obj_give(void) {
  if (__atomic_load_n(&wb_threaded, __ATOMIC_ACQUIRE)) pthread_mutex_unlock(&wb_obj_lock);
}

static int64_t wb_obj_index_in(wb_obj_slot *slots, int64_t cap, intptr_t key) {
  uint64_t h = (uint64_t)key * 0x9E3779B97F4A7C15ull;
  int64_t i = (int64_t)(h >> 20) & (cap - 1);
  while (slots[i].key && slots[i].key != key) i = (i + 1) & (cap - 1);
  return i;
}

static void wb_obj_grow(void) {
  wb_obj_slot *old = wb_obj_slots;
  int64_t old_cap = wb_obj_cap;
  int64_t new_cap = old_cap ? old_cap * 2 : 1024;
  wb_obj_slot *slots = (wb_obj_slot *)wb_table_alloc(sizeof(wb_obj_slot) * (size_t)new_cap);
  for (int64_t i = 0; i < old_cap; ++i) {
    if (old[i].key) slots[wb_obj_index_in(slots, new_cap, old[i].key)] = old[i];
  }
  wb_obj_slots = slots;
  __atomic_store_n(&wb_obj_cap, new_cap, __ATOMIC_RELEASE);
  wb_table_free(old);
}

int64_t _CG_wb_object_state(void *o) {
  if (!o || !__atomic_load_n(&wb_obj_cap, __ATOMIC_ACQUIRE)) return 0;
  wb_obj_take();
  int64_t v = wb_obj_cap ? wb_obj_slots[wb_obj_index_in(wb_obj_slots, wb_obj_cap, (intptr_t)o)].val : 0;
  wb_obj_give();
  return v;
}

int64_t _CG_wb_set_object_state(void *o, int64_t v) {
  if (!o) return 0;
  wb_obj_take();
  if ((wb_obj_used + 1) * 2 > wb_obj_cap) wb_obj_grow();
  int64_t i = wb_obj_index_in(wb_obj_slots, wb_obj_cap, (intptr_t)o);
  int64_t old = wb_obj_slots[i].val;
  if (!wb_obj_slots[i].key) {
    wb_obj_slots[i].key = (intptr_t)o;
    ++wb_obj_used;
  }
  wb_obj_slots[i].val = v;
  wb_obj_give();
  return old;
}

// Own's drops free what they drop (FO-50): only the start of a block the
// collector allocated (not a constant, a stack object or part of one).
// `LANGWB_FREE_SCRIBBLE=1` fills a block before freeing it, so a use after
// the free reads garbage rather than what was there.
// Step 19 M3: counts, for a value with many holders (a string, a cell's
// or a mutex's handle). A heap block has one holder until it is retained;
// the table keeps the others (`extra`), so a static value (a string
// literal, a global) needs no header and is never counted or freed.
// Without the collector every heap block is in the table; with it, a
// block gets an entry when it is first retained.
static int wb_is_heap(void *p) {
  if (WB_NC) {
    (void)p;
    return 0;  // (no collector: the table knows every block)
  }
#ifndef WB_NO_COLLECTOR
  return GC_base(p) == p;
#else
  (void)p;
  return 0;
#endif
}
// Every count changes under its part's lock (`wb_part`), so counts are atomic when
// tasks run on threads (Step 19 M4): a value rule 8 shares may be
// retained and released by several tasks at once.
int64_t _CG_wb_retain(void *p) {
  if (!p) return 0;
  wb_part *t = wb_part_of(p);
  wb_part_take(t);
  wb_block *b = wb_block_in(t, p);
#ifndef WB_NO_COLLECTOR
  // (With the collector: the block's first count, added while the part is held
  // so two tasks retaining it at once don't both add it.)
  if (!b && wb_is_heap(p)) b = wb_blocks_add_held(t, p, GC_size(p), 0);
#endif
  if (b) ++b->extra;
  wb_part_give(t);
  return (int64_t)(uintptr_t)p;
}
// Whether two values are one object (a local function that captures itself: Own).
int64_t _CG_wb_same(void *a, void *b) { return a == b; }
// One holder lets go: 1 when it was the last (its glue then drops what it
// holds and frees it), else 0 (another holds it, or it is static).
int64_t _CG_wb_release(void *p) {
  if (!p) return 0;
  wb_part *t = wb_part_of(p);
  wb_part_take(t);
  wb_block *b = wb_block_in(t, p);
  int global = b && b->kind == WB_KIND_GLOBAL;
  int found = b != NULL, held = b && b->extra;
  if (!global && held) --b->extra;
  wb_part_give(t);
  if (global) return 0;
  return held ? 0 : found || wb_is_heap(p);
}

int64_t _CG_wb_free(void *o);
// Releases a value that holds nothing (a string), freeing it if last.
int64_t _CG_wb_unref(void *p) { return _CG_wb_release(p) ? _CG_wb_free(p) : 0; }

// Drop functions (`object_set_drop_fn`). A closure's is its kind's (Step 25): its
// first word says which function, with which captures, it is a closure of (code
// generation, FV-78), so it is kept once, by that word. That costs no memory for
// each closure, and can't be left behind by one the collector takes back. Entries
// are only added, and a bigger table replaces a full one, which others may still
// be reading: so old ones are kept.
typedef struct {
  void *kind;
  wb_drop_fn fn;
} wb_kind_drop;
typedef struct {
  size_t cap;
  wb_kind_drop slots[];
} wb_kind_table;
static wb_kind_table *wb_kind_drops;
static size_t wb_kind_used;
static pthread_mutex_t wb_kind_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t wb_kind_slot(wb_kind_table *t, void *kind) {
  size_t i = (size_t)(wb_block_hash(kind) >> 32) & (t->cap - 1);
  void *k;
  while ((k = __atomic_load_n(&t->slots[i].kind, __ATOMIC_ACQUIRE)) && k != kind) i = (i + 1) & (t->cap - 1);
  return i;
}
static wb_drop_fn wb_kind_drop_of(void *kind) {
  wb_kind_table *t = __atomic_load_n(&wb_kind_drops, __ATOMIC_ACQUIRE);
  if (!t || !kind) return NULL;
  size_t i = wb_kind_slot(t, kind);
  return t->slots[i].kind == kind ? t->slots[i].fn : NULL;
}
// The function of closures of `kind`: `fn`, unless it has one.
static wb_drop_fn wb_kind_drop_add(void *kind, wb_drop_fn fn) {
  pthread_mutex_lock(&wb_kind_lock);
  wb_kind_table *t = wb_kind_drops;
  if (!t || (wb_kind_used + 1) * 2 > t->cap) {
    size_t cap = t ? t->cap * 2 : 64;
    wb_kind_table *n = (wb_kind_table *)calloc(1, sizeof(wb_kind_table) + cap * sizeof(wb_kind_drop));
    if (!n) {
      fprintf(stderr, "out of memory (drop functions)\n");
      abort();
    }
    n->cap = cap;
    for (size_t i = 0; t && i < t->cap; ++i)
      if (t->slots[i].kind) n->slots[wb_kind_slot(n, t->slots[i].kind)] = t->slots[i];
    __atomic_store_n(&wb_kind_drops, n, __ATOMIC_RELEASE);
    t = n;
  }
  size_t i = wb_kind_slot(t, kind);
  if (!t->slots[i].kind) {
    t->slots[i].fn = fn;
    __atomic_store_n(&t->slots[i].kind, kind, __ATOMIC_RELEASE);
    ++wb_kind_used;
  }
  fn = t->slots[i].fn;
  pthread_mutex_unlock(&wb_kind_lock);
  return fn;
}

// Any other object's is its own, kept by its address. The collector doesn't know of
// that entry, so a finalizer removes it with the object: else the next object there
// would have it.
#ifndef WB_NO_COLLECTOR
static int wb_any_finalizer;
static void wb_drop_forget(void *o, void *unused) {
  (void)unused;
  wb_part *t = wb_part_of(o);
  wb_part_take(t);
  wb_block *b = wb_block_in(t, o);
  if (b) {
    b->drop_fn = NULL;
    b->extra = 0;
    if (!wb_counting) b->p = WB_REMOVED;
  }
  wb_part_give(t);
}
#endif
// (Both return 0 always: `object_set_drop_fn` branches on it, so that the analysis
// sees `fn(o)`, which isn't called there.)
int64_t _CG_wb_set_drop_fn(void *o, void *fn) {
  if (!o) return 0;
  wb_part *t = wb_part_of(o);
  wb_part_take(t);
  wb_block *b = wb_block_in(t, o);
#ifndef WB_NO_COLLECTOR
  int forget = !WB_NC && !(b && b->drop_fn) && wb_is_heap(o);
  if (!b && wb_is_heap(o)) b = wb_blocks_add_held(t, o, GC_size(o), 0);
#endif
  if (b && b->kind != WB_KIND_GLOBAL) b->drop_fn = (wb_drop_fn)fn;
  wb_part_give(t);
#ifndef WB_NO_COLLECTOR
  if (forget) {
    __atomic_store_n(&wb_any_finalizer, 1, __ATOMIC_RELAXED);
    GC_register_finalizer_no_order(o, wb_drop_forget, NULL, NULL, NULL);
  }
#endif
  return 0;
}
int64_t _CG_wb_set_closure_drop_fn(void *o, void *fn) {
  if (!o) return 0;
  void *kind = *(void **)o;
  // (Under the JIT, one process runs several programs' code, and a later one's may be
  // where an earlier one's was: each closure's own, there.)
  if (!kind || _CG_wb_hosted) return _CG_wb_set_drop_fn(o, fn);
  wb_drop_fn has = wb_kind_drop_of(kind);
  if (!has) has = wb_kind_drop_add(kind, (wb_drop_fn)fn);
  // (Two for one kind, as `if c then a else b` may give: this closure's own, then.)
  return has == (wb_drop_fn)fn ? 0 : _CG_wb_set_drop_fn(o, fn);
}

// Releases one holder of `o`. The last one's calls its drop function, if it has
// one, with no lock held, and frees `o`. 1 if it was the last.
static int64_t wb_drop_with(void *o, int closure) {
  if (!o) return 0;
  wb_part *t = wb_part_of(o);
  wb_part_take(t);
  wb_block *b = wb_block_in(t, o);
  if (b && (b->kind == WB_KIND_GLOBAL || b->extra > 0)) {
    if (b->kind != WB_KIND_GLOBAL) --b->extra;
    wb_part_give(t);
    return 0;
  }
  wb_drop_fn fn = b ? b->drop_fn : NULL;
  if (b) b->drop_fn = NULL;
  int should_free = (b != NULL) || wb_is_heap(o);
  wb_part_give(t);
  if (!should_free) return 0;
  if (!fn && closure) fn = wb_kind_drop_of(*(void **)o);
  if (fn) fn(o);
  _CG_wb_free(o);
  return 1;
}
int64_t _CG_wb_drop_with_fn(void *o) { return wb_drop_with(o, 0); }
// (Of a type with closures in it. Others aren't looked up: a record's first word may be
// any number.)
int64_t _CG_wb_drop_closure(void *o) { return wb_drop_with(o, 1); }

static int wb_acc_has(void *o);
static void wb_mutex_forget(void *o);

#ifndef WB_NO_COLLECTOR
static int64_t wb_tasks;  // threads made and not joined yet
enum { WB_LEAVE_MAX = 128 };
#endif
int64_t _CG_wb_free(void *o) {
  static int scribble_flag = -1;
  int scribble = __atomic_load_n(&scribble_flag, __ATOMIC_ACQUIRE);
  if (scribble < 0) {
    const char *e = getenv("LANGWB_FREE_SCRIBBLE");
    scribble = e && e[0] == '1';
    __atomic_store_n(&scribble_flag, scribble, __ATOMIC_RELEASE);
  }
  if (!o) return 0;
  int kind = 0;
  size_t size;
  // A global's object lives to the end: a free of one (a match's shell
  // that was a nullary constant, `Leaf`) does nothing.
  int global;
  size_t known = wb_blocks_take(o, &kind, &global);
  if (global) return 0;
  if (WB_NC) {
    size = known;
    if (!size) return 0;
  } else {
#ifndef WB_NO_COLLECTOR
    if (GC_base(o) != o) return 0;
    size = GC_size(o);
    // (A block a count was kept for is in the table too: its entry goes.)
    size_t counted = known;
    // (While counting, the table has every block: one it doesn't have was
    // freed before. Freeing it again would corrupt the collector's lists.)
    if (wb_counting && !counted) {
      __atomic_fetch_add(&wb_freed_twice, 1, __ATOMIC_RELAXED);
      return 0;
    }
    if (counted && wb_counting) size = counted;
#else
    return 0;
#endif
  }
  if (wb_counting) {
    __atomic_fetch_add(&wb_freed_bytes, size, __ATOMIC_RELAXED);
    __atomic_fetch_add(&wb_freed_blocks, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&wb_kind_freed[kind], size, __ATOMIC_RELAXED);
    __atomic_fetch_add(&wb_kind_freed_n[kind], 1, __ATOMIC_RELAXED);
  }
#ifndef WB_NO_COLLECTOR
  if (__atomic_load_n(&wb_any_finalizer, __ATOMIC_RELAXED)) GC_register_finalizer_no_order(o, NULL, NULL, NULL, NULL);
#endif
  if (scribble) memset(o, 0xdb, size);
  // (A block a language's oracle keeps a state or race-oracle access history
  // for stays allocated, in quarantine: its address is never reused, so the
  // state/history stays its own, and a use after its drop finds it. Step 19 M5.)
  if (_CG_wb_object_state(o) != 0 || wb_acc_has(o)) return 1;
  wb_mutex_forget(o);
  if (WB_NC) {
    free(o);
  } else {
#ifndef WB_NO_COLLECTOR
    // (GC_FREE takes the collector's one lock, which tasks running at once
    // wait for: they leave a small block for it to find. Cleared, so that
    // nothing is kept by one a stale word on a stack points at. Larger ones
    // cost more collections than the lock does.)
    if (!scribble && size <= WB_LEAVE_MAX && __atomic_load_n(&wb_tasks, __ATOMIC_RELAXED) > 1) memset(o, 0, size);
    else GC_FREE(o);
#endif
  }
  return 1;
}

// ---------------------------------------------------------------------------
// Step 18 W5: a race oracle for fork-join tasks run one after another (a
// language's `scope` and `spawn`, in a sequential schedule). The runtime
// keeps where the program is: a stack of (scope instance, branch), a
// branch being the parent's code after its k-th spawn (2k) or the i-th
// task (2i+1). Each access to a checked object records where it was; two
// accesses may run at once when, at the first level their places differ
// in branch (within one scope instance), they are two tasks, or task i and
// the parent's code after spawn k >= i. A write involved makes a race. As
// the language's checker decides it, exactly, with no threads or timing.
typedef struct {
  int64_t scope, branch, spawns;
} wb_place;
static wb_place *wb_here;
static int64_t wb_here_n, wb_here_cap, wb_scope_ids;

int64_t _CG_wb_scope_begin(int64_t unused) {
  (void)unused;
  if (wb_here_n == wb_here_cap) {
    wb_here_cap = wb_here_cap ? wb_here_cap * 2 : 16;
    wb_here = (wb_place *)realloc(wb_here, sizeof(wb_place) * (size_t)wb_here_cap);
  }
  wb_here[wb_here_n].scope = ++wb_scope_ids;
  wb_here[wb_here_n].branch = 0;
  wb_here[wb_here_n].spawns = 0;
  ++wb_here_n;
  return 0;
}
int64_t _CG_wb_scope_end(int64_t unused) {
  (void)unused;
  if (wb_here_n > 0) --wb_here_n;
  return 0;
}
// A spawn in the innermost scope: its task's number (from 1); the
// parent's code after it is that scope's branch 2k.
int64_t _CG_wb_spawned(int64_t unused) {
  (void)unused;
  if (!wb_here_n) return 0;
  wb_place *p = &wb_here[wb_here_n - 1];
  p->branch = 2 * ++p->spawns;
  return p->spawns;
}
int64_t _CG_wb_task_begin(int64_t i) {
  if (wb_here_n) wb_here[wb_here_n - 1].branch = 2 * i + 1;
  return 0;
}
int64_t _CG_wb_task_end(int64_t i) {
  (void)i;
  if (wb_here_n) wb_here[wb_here_n - 1].branch = 2 * wb_here[wb_here_n - 1].spawns;
  return 0;
}

typedef struct {
  int64_t write, n;
  int64_t *path;  // n pairs: scope, branch
} wb_access;
typedef struct {
  intptr_t key;
  wb_access *acc;
  int64_t n, cap;
} wb_acc_slot;
static wb_acc_slot *wb_acc_slots;
static int64_t wb_acc_cap, wb_acc_used;

static int64_t wb_acc_index(intptr_t key) {
  uint64_t h = (uint64_t)key * 0x9E3779B97F4A7C15ull;
  int64_t i = (int64_t)(h >> 20) & (wb_acc_cap - 1);
  while (wb_acc_slots[i].key && wb_acc_slots[i].key != key) i = (i + 1) & (wb_acc_cap - 1);
  return i;
}
static int wb_acc_has(void *o) {
  if (!o || !wb_acc_cap) return 0;
  return wb_acc_slots[wb_acc_index((intptr_t)o)].key == (intptr_t)o;
}
static void wb_acc_grow(void) {
  wb_acc_slot *old = wb_acc_slots;
  int64_t old_cap = wb_acc_cap;
  wb_acc_cap = old_cap ? old_cap * 2 : 256;
  // Uncollectable: it holds its objects, so an address isn't reused.
  wb_acc_slots = (wb_acc_slot *)wb_table_alloc(sizeof(wb_acc_slot) * (size_t)wb_acc_cap);
  for (int64_t i = 0; i < old_cap; ++i)
    if (old[i].key) wb_acc_slots[wb_acc_index(old[i].key)] = old[i];
  wb_table_free(old);
}
static int wb_may_run_at_once(const wb_access *a) {
  for (int64_t d = 0; d < a->n && d < wb_here_n; ++d) {
    if (a->path[2 * d] != wb_here[d].scope) return 0;
    int64_t x = a->path[2 * d + 1], y = wb_here[d].branch;
    if (x == y) continue;
    if ((x & 1) && (y & 1)) return 1;      // two tasks
    if (!(x & 1) && !(y & 1)) return 0;    // the parent's code, in order
    int64_t task = (x & 1) ? x : y, parent = (x & 1) ? y : x;
    return parent / 2 >= task / 2;         // after the task's spawn (k >= i)
  }
  return 0;  // one place is within the other's segment: in order
}
static int wb_same_place(const wb_access *a, int64_t write) {
  if (a->write != write || a->n != wb_here_n) return 0;
  for (int64_t d = 0; d < a->n; ++d)
    if (a->path[2 * d] != wb_here[d].scope || a->path[2 * d + 1] != wb_here[d].branch) return 0;
  return 1;
}
// An access to `o` (`write` 1 or 0): 0, or 1 when it races with a write
// before it, 2 when (a write) it races with a read before it.
int64_t _CG_wb_access(void *o, int64_t write) {
  if (!o) return 0;
  if ((wb_acc_used + 1) * 2 > wb_acc_cap) wb_acc_grow();
  wb_acc_slot *s = &wb_acc_slots[wb_acc_index((intptr_t)o)];
  if (!s->key) {
    s->key = (intptr_t)o;
    ++wb_acc_used;
  }
  int64_t race = 0;
  for (int64_t i = 0; i < s->n && !race; ++i) {
    if (!s->acc[i].write && !write) continue;
    if (wb_may_run_at_once(&s->acc[i])) race = s->acc[i].write ? 1 : 2;
  }
  for (int64_t i = 0; i < s->n; ++i)
    if (wb_same_place(&s->acc[i], write)) return race;
  if (s->n == s->cap) {
    s->cap = s->cap ? s->cap * 2 : 4;
    s->acc = (wb_access *)realloc(s->acc, sizeof(wb_access) * (size_t)s->cap);
  }
  wb_access *a = &s->acc[s->n++];
  a->write = write;
  a->n = wb_here_n;
  a->path = (int64_t *)malloc(sizeof(int64_t) * 2 * (size_t)(wb_here_n ? wb_here_n : 1));
  for (int64_t d = 0; d < wb_here_n; ++d) {
    a->path[2 * d] = wb_here[d].scope;
    a->path[2 * d + 1] = wb_here[d].branch;
  }
  return race;
}

// Step 21: `LANGWB_CHECK_RANGES=1`: `v`, at `at` (line * 10000 + column), is in
// the range the analysis gave it, or the analysis has a bug.
int64_t _CG_wb_range_probe(int64_t v, int64_t lo, int64_t hi, int64_t nz, int64_t at) {
  if (v >= lo && v <= hi && (v || !nz)) return 0;
  fflush(stdout);
  fprintf(stderr, "langwb: range check: %lld at %lld:%lld is outside [%lld, %lld]%s\n", (long long)v, (long long)(at / 10000),
          (long long)(at % 10000), (long long)lo, (long long)hi, nz ? " not 0" : "");
  exit(71);
}

// Step 20 M4: a lock-order oracle for tasks run one after another. The
// runtime keeps the locks held and, per mutex, those locked inside it.
// `_CG_wb_order_lock(m)` returns 0, 1 when `m` is held already, or 2 when
// `m` was before (through any others) locked outside a mutex held now: with
// threads, such a program may stop forever. `_CG_wb_order_unlock(m)` ends
// the lock. A mutex locked inside another, or outside one, gets a state (4,
// if it has none), so its address isn't reused.
typedef struct {
  void *key, **in;  // the mutexes locked while `key` was held
  int64_t n, cap, seen;
} wb_order_node;
static wb_order_node *wb_order;
static int64_t wb_order_cap, wb_order_used, wb_order_walk;
static void **wb_held;
static int64_t wb_held_n, wb_held_cap;
static int64_t wb_order_index(void *o) {
  int64_t i = (int64_t)(((uint64_t)(intptr_t)o * 0x9E3779B97F4A7C15ull) >> 20) & (wb_order_cap - 1);
  while (wb_order[i].key && wb_order[i].key != o) i = (i + 1) & (wb_order_cap - 1);
  return i;
}
static int64_t wb_order_at(void *o) {
  if ((wb_order_used + 1) * 2 > wb_order_cap) {
    wb_order_node *old = wb_order;
    int64_t old_cap = wb_order_cap;
    wb_order_cap = old_cap ? old_cap * 2 : 64;
    wb_order = (wb_order_node *)calloc((size_t)wb_order_cap, sizeof(wb_order_node));
    for (int64_t i = 0; i < old_cap; ++i)
      if (old[i].key) wb_order[wb_order_index(old[i].key)] = old[i];
    free(old);
  }
  int64_t i = wb_order_index(o);
  if (!wb_order[i].key) {
    wb_order[i].key = o;
    ++wb_order_used;
    if (_CG_wb_object_state(o) == 0) _CG_wb_set_object_state(o, 4);
  }
  return i;
}
// Is a held mutex reached from `o`? (Nothing is added to the table here.)
static int wb_order_reaches_held(void *o) {
  int64_t n = 0, cap = 64, walk = ++wb_order_walk;
  int found = 0;
  void **todo = (void **)malloc(sizeof(void *) * (size_t)cap);
  todo[n++] = o;
  while (n > 0 && !found) {
    wb_order_node *x = &wb_order[wb_order_index(todo[--n])];
    if (!x->key || x->seen == walk) continue;
    x->seen = walk;
    for (int64_t h = 0; h < wb_held_n; ++h)
      if (wb_held[h] == x->key) found = 1;
    if (n + x->n > cap) {
      cap = (n + x->n) * 2;
      todo = (void **)realloc(todo, sizeof(void *) * (size_t)cap);
    }
    for (int64_t i = 0; i < x->n; ++i) todo[n++] = x->in[i];
  }
  free(todo);
  return found;
}
int64_t _CG_wb_order_lock(void *o) {
  if (!o) return 0;
  int64_t r = 0;
  for (int64_t h = 0; h < wb_held_n; ++h)
    if (wb_held[h] == o) r = 1;
  if (!r && wb_held_n > 0) {
    wb_order_at(o);
    if (wb_order_reaches_held(o)) r = 2;
    // Inside the innermost (that one is already inside the others).
    wb_order_node *x = &wb_order[wb_order_at(wb_held[wb_held_n - 1])];
    int known = 0;
    for (int64_t i = 0; i < x->n && !known; ++i) known = x->in[i] == o;
    if (!known) {
      if (x->n == x->cap) {
        x->cap = x->cap ? x->cap * 2 : 4;
        x->in = (void **)realloc(x->in, sizeof(void *) * (size_t)x->cap);
      }
      x->in[x->n++] = o;
    }
  }
  if (wb_held_n == wb_held_cap) {
    wb_held_cap = wb_held_cap ? wb_held_cap * 2 : 16;
    wb_held = (void **)realloc(wb_held, sizeof(void *) * (size_t)wb_held_cap);
  }
  wb_held[wb_held_n++] = o;
  return r;
}
int64_t _CG_wb_order_unlock(void *o) {
  if (!o) return 0;
  for (int64_t h = wb_held_n - 1; h >= 0; --h) {
    if (wb_held[h] == o) {
      for (int64_t j = h; j + 1 < wb_held_n; ++j) wb_held[j] = wb_held[j + 1];
      --wb_held_n;
      break;
    }
  }
  return 0;
}

// A few int64 cells on the heap, zeroed (`_CG_wb_cells(n)`), read and
// written by index; freed with `_CG_wb_free`. For a language's run-time
// checks whose counters a closure reads while they change: a variable a
// closure captures and that is assigned after is boxed by code generation,
// and nothing frees the box; a pointer to cells is never assigned (Own's
// oracle, Step 19).
int64_t _CG_wb_cells(int64_t n) { return (int64_t)(uintptr_t)wb_alloc((size_t)(n > 0 ? n : 1) * 8, 0); }
int64_t _CG_wb_cell(int64_t p, int64_t i) { return ((int64_t *)(uintptr_t)p)[i]; }
int64_t _CG_wb_set_cell(int64_t p, int64_t i, int64_t v) { return ((int64_t *)(uintptr_t)p)[i] = v; }

// Step 18 W5 (sharing): marks `o` and every heap block it reaches (words
// that point at the start of one, conservatively) that has no state yet
// with `state`. A language's oracle marks what it shares, and traps on a
// store into it.
int64_t _CG_wb_mark_reach(void *o, int64_t state) {
  int64_t marked = 0, n = 0, cap = 64;
  void **stack = (void **)malloc(sizeof(void *) * (size_t)cap);
  if (o) stack[n++] = o;
  while (n > 0) {
    void *p = stack[--n];
    size_t size = wb_block_size(p);
    if (!size || _CG_wb_object_state(p) != 0) continue;
    _CG_wb_set_object_state(p, state);
    ++marked;
    size_t words = size / sizeof(void *);
    for (size_t w = 0; w < words; ++w) {
      void *q = ((void **)p)[w];
      if (!q || !wb_block_size(q)) continue;
      if (n == cap) {
        cap *= 2;
        stack = (void **)realloc(stack, sizeof(void *) * (size_t)cap);
      }
      stack[n++] = q;
    }
  }
  free(stack);
  return marked;
}

// ---------------------------------------------------------------------------
// Step 18 W7: real threads for fork-join tasks. `_CG_wb_spawn(f, a)` runs
// `f(a)` on a new thread (made by the collector, which scans its stack) and
// returns a handle; `_CG_wb_join(h)` waits for it and returns 1 (0 for no
// handle). `f` is a function of one pointer returning an int64 (a
// language's entry for its tasks: Own's `own_run(t)` calls the task `t`).
// A thread that can't be made runs `f(a)` at once. `_CG_wb_mutex_lock(m)`
// and `_CG_wb_mutex_unlock(m)` lock a mutex named by an object (a lock
// per object, made on first use, in the side table's way).
typedef int64_t (*wb_task_fn)(void *);
typedef struct {
  wb_task_fn f;
  void *a;
  pthread_t th;
  int started;
} wb_thread;
static void *wb_thread_main(void *p) {
  wb_thread *t = (wb_thread *)p;
  t->f(t->a);
  return NULL;
}
int64_t _CG_wb_spawn(void *f, void *a) {
  __atomic_store_n(&wb_threaded, 1, __ATOMIC_RELEASE);
  // Uncollectable: it holds the task's closure while the thread runs.
  wb_thread *t = (wb_thread *)wb_table_alloc(sizeof(wb_thread));
  t->f = (wb_task_fn)f;
  t->a = a;
#ifdef WB_NO_COLLECTOR
  t->started = pthread_create(&t->th, NULL, wb_thread_main, t) == 0;
#else
  t->started = GC_pthread_create(&t->th, NULL, wb_thread_main, t) == 0;
  if (t->started) __atomic_fetch_add(&wb_tasks, 1, __ATOMIC_RELAXED);
#endif
  if (!t->started) t->f(t->a);
  return (int64_t)(intptr_t)t;
}
int64_t _CG_wb_join(int64_t h) {
  if (!h) return 0;
  wb_thread *t = (wb_thread *)(intptr_t)h;
#ifdef WB_NO_COLLECTOR
  if (t->started) pthread_join(t->th, NULL);
#else
  if (t->started) {
    GC_pthread_join(t->th, NULL);
    __atomic_fetch_sub(&wb_tasks, 1, __ATOMIC_RELAXED);
  }
#endif
  wb_table_free(t);
  return 1;
}

typedef struct {
  intptr_t key;  // 0 empty, 1 removed
  pthread_mutex_t *m;
} wb_mutex_slot;
#define WB_MUTEX_REMOVED ((intptr_t)1)
static wb_mutex_slot *wb_mutex_slots;
static int64_t wb_mutex_cap, wb_mutex_used;
static pthread_mutex_t wb_mutex_table_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t wb_mutex_index_in(wb_mutex_slot *slots, int64_t cap, intptr_t key) {
  uint64_t h = (uint64_t)key * 0x9E3779B97F4A7C15ull;
  int64_t i = (int64_t)(h >> 20) & (cap - 1);
  int64_t tomb = -1;
  while (slots[i].key && slots[i].key != key) {
    if (slots[i].key == WB_MUTEX_REMOVED && tomb < 0) tomb = i;
    i = (i + 1) & (cap - 1);
  }
  return slots[i].key == key || tomb < 0 ? i : tomb;
}
static pthread_mutex_t *wb_mutex_of(void *o) {
  pthread_mutex_lock(&wb_mutex_table_lock);
  if ((wb_mutex_used + 1) * 2 > wb_mutex_cap) {
    wb_mutex_slot *old = wb_mutex_slots;
    int64_t old_cap = wb_mutex_cap, live = 0, new_cap = 64;
    for (int64_t i = 0; i < old_cap; ++i)
      if (old[i].key && old[i].key != WB_MUTEX_REMOVED) ++live;
    while (new_cap < (live + 1) * 4) new_cap *= 2;
    wb_mutex_slot *slots = (wb_mutex_slot *)wb_table_alloc(sizeof(wb_mutex_slot) * (size_t)new_cap);
    wb_mutex_used = 0;
    for (int64_t i = 0; i < old_cap; ++i) {
      if (old[i].key && old[i].key != WB_MUTEX_REMOVED) {
        slots[wb_mutex_index_in(slots, new_cap, old[i].key)] = old[i];
        ++wb_mutex_used;
      }
    }
    wb_mutex_slots = slots;
    __atomic_store_n(&wb_mutex_cap, new_cap, __ATOMIC_RELEASE);
    wb_table_free(old);
  }
  wb_mutex_slot *s = &wb_mutex_slots[wb_mutex_index_in(wb_mutex_slots, wb_mutex_cap, (intptr_t)o)];
  if (!s->key || s->key == WB_MUTEX_REMOVED) {
    if (!s->key) ++wb_mutex_used;
    s->key = (intptr_t)o;
    s->m = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    pthread_mutex_init(s->m, NULL);
  }
  pthread_mutex_t *m = s->m;
  pthread_mutex_unlock(&wb_mutex_table_lock);
  return m;
}
static void wb_mutex_forget(void *o) {
  if (!o || !__atomic_load_n(&wb_mutex_cap, __ATOMIC_ACQUIRE)) return;
  pthread_mutex_lock(&wb_mutex_table_lock);
  int64_t i = wb_mutex_index_in(wb_mutex_slots, wb_mutex_cap, (intptr_t)o);
  pthread_mutex_t *m = NULL;
  if (wb_mutex_slots[i].key == (intptr_t)o) {
    m = wb_mutex_slots[i].m;
    wb_mutex_slots[i].key = WB_MUTEX_REMOVED;
    wb_mutex_slots[i].m = NULL;
  }
  pthread_mutex_unlock(&wb_mutex_table_lock);
  if (m) {
    pthread_mutex_destroy(m);
    free(m);
  }
}
int64_t _CG_wb_mutex_lock(void *o) {
  if (o) pthread_mutex_lock(wb_mutex_of(o));
  return 0;
}
int64_t _CG_wb_mutex_unlock(void *o) {
  if (o) pthread_mutex_unlock(wb_mutex_of(o));
  return 0;
}

int64_t _CG_wb_count_object_states(int64_t v) {
  if (!__atomic_load_n(&wb_obj_cap, __ATOMIC_ACQUIRE)) return 0;
  wb_obj_take();
  int64_t n = 0;
  for (int64_t i = 0; i < wb_obj_cap; ++i) {
    if (wb_obj_slots[i].key && wb_obj_slots[i].val == v) ++n;
  }
  wb_obj_give();
  return n;
}
