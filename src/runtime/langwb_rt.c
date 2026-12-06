#include <stdbool.h>
#include <gc/gc.h>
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

int _CG_wb_consume_stdout_dirty(void) {
  int d = g_wb_stdout_dirty;
  g_wb_stdout_dirty = 0;
  return d;
}

// Note: _CG_wb_print_begin/_end save and restore g_wb_emit_sink via a single
// slot, assuming value printers do not recursively invoke print().
void *_CG_wb_print_begin(void) {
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

// `LANGWB_ALLOC_STATS=1`: at exit, the bytes the program allocated and the
// bytes its drops freed (`_CG_wb_free`), on stderr. With the collector off
// (Boehm's `GC_DONT_GC=1`), the rest is what a program without a collector
// would leak (plus what is live at exit).
static uint64_t wb_freed_bytes, wb_freed_blocks;
// Set by langwb itself: under the JIT a program shares langwb's heap (and
// compile-time code runs there too), so only a built program reports.
int _CG_wb_hosted = 0;
static uint64_t wb_alloc_base;
static unsigned long wb_gc_base;
static pid_t wb_stats_pid;
static void wb_alloc_stats(void) {
  if (getpid() != wb_stats_pid) return;
  uint64_t total = (uint64_t)GC_get_total_bytes() - wb_alloc_base;
  fprintf(stderr, "alloc bytes=%llu freed_by_drops=%llu (%llu blocks) not_freed=%llu collections=%lu\n",
          (unsigned long long)total, (unsigned long long)wb_freed_bytes,
          (unsigned long long)wb_freed_blocks,
          (unsigned long long)(total > wb_freed_bytes ? total - wb_freed_bytes : 0),
          (unsigned long)(GC_get_gc_no() - wb_gc_base));
}
void _CG_gc_init(void) {
  GC_INIT();
  const char *e = getenv("LANGWB_ALLOC_STATS");
  if (e && e[0] == '1' && !_CG_wb_hosted) {
    wb_alloc_base = (uint64_t)GC_get_total_bytes();
    wb_gc_base = (unsigned long)GC_get_gc_no();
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
  WbCons *c = (WbCons *)GC_MALLOC(sizeof(WbCons));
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

static void wb_tag_fail(const char *fn, int64_t expected, int64_t got) {
  fprintf(stderr, "langwb: %s expected %s element, got %s\n", fn, wb_tag_name(expected),
          wb_tag_name(got));
  exit(1);
}

int64_t _CG_wb_head(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  if (!c) return 0;
  if (c->elem_tag != WB_TAG_INT) wb_tag_fail("head", WB_TAG_INT, c->elem_tag);
  return c->head;
}

int64_t _CG_wb_head_tag(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  return c ? c->elem_tag : -1;
}

const char *_CG_wb_head_str(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  if (!c) return "";
  if (c->elem_tag != WB_TAG_STR) wb_tag_fail("head_str", WB_TAG_STR, c->elem_tag);
  return c->head ? (const char *)(uintptr_t)c->head : "";
}

int8_t _CG_wb_head_bool(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  if (!c) return 0;
  if (c->elem_tag != WB_TAG_BOOL) wb_tag_fail("head_bool", WB_TAG_BOOL, c->elem_tag);
  return c->head != 0 ? 1 : 0;
}

int64_t _CG_wb_head_list(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  if (!c) return 0;
  if (c->elem_tag != WB_TAG_LIST) wb_tag_fail("head_list", WB_TAG_LIST, c->elem_tag);
  return c->head;
}

int64_t _CG_wb_tail(int64_t xs) {
  WbCons *c = (WbCons *)(uintptr_t)xs;
  return c ? (int64_t)(uintptr_t)c->tail : 0;
}

int64_t _CG_wb_is_nil(int64_t xs) { return xs == 0 ? 1 : 0; }

int64_t _CG_wb_list_len(int64_t xs) {
  int64_t n = 0;
  for (WbCons *c = (WbCons *)(uintptr_t)xs; c; c = c->tail) ++n;
  return n;
}

int64_t _CG_wb_match_fail(void) {
  fprintf(stderr, "langwb: no pattern matched the value\n");
  exit(1);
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

// --- I/O primitives (always write to stdout) ---------------------------------

int64_t _CG_wb_print_i64(int64_t v, int64_t nl) {
  printf("%lld", (long long)v);
  if (nl) putchar('\n');
  fflush(stdout);
  return 0;
}

int64_t _CG_wb_print_bool(int8_t v, int64_t nl) {
  fputs(v ? "true" : "false", stdout);
  if (nl) putchar('\n');
  fflush(stdout);
  return 0;
}

int64_t _CG_wb_print_str(const char *s, int64_t nl) {
  if (s) fputs(s, stdout);
  if (nl) putchar('\n');
  fflush(stdout);
  return 0;
}

int64_t _CG_wb_print_list(int64_t xs, int64_t nl) {
  WbEmitSinkFn saved = g_wb_emit_sink;
  g_wb_emit_sink = NULL;
  _CG_wb_emit_list(xs);
  g_wb_emit_sink = saved;
  if (nl) putchar('\n');
  fflush(stdout);
  return 0;
}

// --- String primitives (GC-allocated) ----------------------------------------

const char *_CG_wb_str_concat(const char *a, const char *b) {
  size_t la = a ? strlen(a) : 0;
  size_t lb = b ? strlen(b) : 0;
  char *out = (char *)GC_MALLOC_ATOMIC(la + lb + 1);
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
  char *out = (char *)GC_MALLOC_ATOMIC(n + 1);
  if (n > 0) memcpy(out, s + start, n);
  out[n] = '\0';
  return out;
}

const char *_CG_wb_int_to_str(int64_t v) {
  char buf[32];
  int n = snprintf(buf, sizeof(buf), "%lld", (long long)v);
  if (n < 0) n = 0;
  char *out = (char *)GC_MALLOC_ATOMIC((size_t)n + 1);
  memcpy(out, buf, (size_t)n);
  out[n] = '\0';
  return out;
}

int64_t _CG_wb_str_to_int(const char *s) {
  if (!s) return 0;
  return (int64_t)strtoll(s, NULL, 10);
}

/* A C function with `bool` in its signature, for the tests of `prim`
 * signatures with `bool` (Step 14 C2): no standard C function has one. */
bool _CG_wb_test_bool_not(bool b) { return !b; }

// ---------------------------------------------------------------------------
// An object side table (Step 17 M4): an int64 state per heap object, by its
// address, for a language's run-time checks (Own's oracle: a value with a
// drop is live, then dropped, once). A language binds these with
// `prim ... c_call`. The table is uncollectable and holds its objects, so an
// address is never reused while it has a state. Open addressing; a state
// of 0 is "none".
typedef struct {
  intptr_t key;
  int64_t val;
} wb_obj_slot;
static wb_obj_slot *wb_obj_slots;
static int64_t wb_obj_cap, wb_obj_used;

static int64_t wb_obj_index(intptr_t key) {
  uint64_t h = (uint64_t)key * 0x9E3779B97F4A7C15ull;
  int64_t i = (int64_t)(h >> 20) & (wb_obj_cap - 1);
  while (wb_obj_slots[i].key && wb_obj_slots[i].key != key) i = (i + 1) & (wb_obj_cap - 1);
  return i;
}

static void wb_obj_grow(void) {
  wb_obj_slot *old = wb_obj_slots;
  int64_t old_cap = wb_obj_cap;
  wb_obj_cap = old_cap ? old_cap * 2 : 1024;
  wb_obj_slots = (wb_obj_slot *)GC_MALLOC_UNCOLLECTABLE(sizeof(wb_obj_slot) * (size_t)wb_obj_cap);
  memset(wb_obj_slots, 0, sizeof(wb_obj_slot) * (size_t)wb_obj_cap);
  for (int64_t i = 0; i < old_cap; ++i) {
    if (old[i].key) wb_obj_slots[wb_obj_index(old[i].key)] = old[i];
  }
  if (old) GC_FREE(old);
}

int64_t _CG_wb_object_state(void *o) {
  if (!o || !wb_obj_cap) return 0;
  return wb_obj_slots[wb_obj_index((intptr_t)o)].val;
}

int64_t _CG_wb_set_object_state(void *o, int64_t v) {
  if (!o) return 0;
  if ((wb_obj_used + 1) * 2 > wb_obj_cap) wb_obj_grow();
  int64_t i = wb_obj_index((intptr_t)o);
  int64_t old = wb_obj_slots[i].val;
  if (!wb_obj_slots[i].key) {
    wb_obj_slots[i].key = (intptr_t)o;
    ++wb_obj_used;
  }
  wb_obj_slots[i].val = v;
  return old;
}

// Own's drops free what they drop (FO-50): only the start of a block the
// collector allocated (not a constant, a stack object or part of one).
// `LANGWB_FREE_SCRIBBLE=1` fills a block before freeing it, so a use after
// the free reads garbage rather than what was there.
int64_t _CG_wb_free(void *o) {
  static int scribble = -1;
  if (scribble < 0) {
    const char *e = getenv("LANGWB_FREE_SCRIBBLE");
    scribble = e && e[0] == '1';
  }
  if (!o || GC_base(o) != o) return 0;
  wb_freed_bytes += GC_size(o);
  ++wb_freed_blocks;
  if (scribble) memset(o, 0xdb, GC_size(o));
  GC_FREE(o);
  return 1;
}

int64_t _CG_wb_count_object_states(int64_t v) {
  int64_t n = 0;
  for (int64_t i = 0; i < wb_obj_cap; ++i) {
    if (wb_obj_slots[i].key && wb_obj_slots[i].val == v) ++n;
  }
  return n;
}
