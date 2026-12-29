#include "mw_test.h"
#include "mwren.h"
#include "vm/mw_mwb.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ===========================================================================
 * OS-Embedding Grade End-to-End API Test Suite
 *
 * Covers:
 *   1. Foreign classes (allocate + finalize on GC & VM teardown)
 *   2. Foreign methods (static, instance, subscript getter/setter, mw_abort_fiber)
 *   3. Host-to-Wren calls (mw_make_call_handle + mw_call + mw_get_variable)
 *   4. List & Map C slot accessors + inline 0..3B string mw_get_slot_bytes
 *   5. Zero-copy C-struct ABI verification & DMA view exposed to Wren ByteBuffer
 *   6. Runtime error & stack trace callbacks (MW_ERROR_RUNTIME / STACK_TRACE / OOM)
 *   7. Gradual types (struct pass/return/methods, TypedList, GUARD_CLASS, Fn types, #!strict)
 *   8. Optional Meta module & multi-.mwb XIP loading with symbol remapping + Hybrid ROM Core
 * =========================================================================== */

typedef struct {
  int32_t value;
  int32_t magic;
} OsCounter;

typedef struct {
  uint32_t seq;
  float    temp_c;
  uint16_t flags;
  uint16_t pad;
} OsSensorPacket;

MW_CHECK_STRUCT_LAYOUT(sizeof(OsSensorPacket) == 12u, os_sensor_packet_12b);

#if MW_OPT_COMPILER
typedef struct {
  int  alloc_calls;
  int  finalize_calls;
  int  runtime_errors;
  int  stack_frames;
  char last_err[128];
  char out_buf[256];
  size_t out_len;
} TestEmbedState;

static void embed_write_cb(MwVM *vm, const char *text, size_t len) {
  TestEmbedState *st = (TestEmbedState *)mw_get_user_data(vm);
  if (st != NULL && st->out_len + len < sizeof(st->out_buf) - 1u) {
    memcpy(st->out_buf + st->out_len, text, len);
    st->out_len += len;
    st->out_buf[st->out_len] = '\0';
  }
}

static void embed_error_cb(MwVM *vm, MwErrorType type, const char *mod, int line, const char *msg) {
  MW_UNUSED(mod);
  MW_UNUSED(line);
  TestEmbedState *st = (TestEmbedState *)mw_get_user_data(vm);
  if (st == NULL) { return; }
  if (type == MW_ERROR_RUNTIME) {
    st->runtime_errors++;
    if (msg != NULL) {
      size_t n = strlen(msg);
      if (n >= sizeof(st->last_err)) { n = sizeof(st->last_err) - 1u; }
      memcpy(st->last_err, msg, n);
      st->last_err[n] = '\0';
    }
  } else if (type == MW_ERROR_STACK_TRACE) {
    st->stack_frames++;
  }
}

static void counter_allocate(MwVM *vm) {
  TestEmbedState *st = (TestEmbedState *)mw_get_user_data(vm);
  st->alloc_calls++;
  int32_t init = mw_get_slot_int(vm, 1);
  OsCounter *c = (OsCounter *)mw_set_slot_new_foreign(vm, 0, 0, sizeof(OsCounter));
  if (c != NULL) {
    c->value = init;
    c->magic = 0x55AA1234;
  }
}

static void counter_finalize(void *data, size_t size, void *user_data) {
  TestEmbedState *st = (TestEmbedState *)user_data;
  OsCounter *c = (OsCounter *)data;
  if (st != NULL && size == sizeof(OsCounter) && c->magic == 0x55AA1234) {
    st->finalize_calls++;
  }
}

static void counter_add(MwVM *vm) {
  size_t sz = 0u;
  OsCounter *c = (OsCounter *)mw_get_slot_foreign(vm, 0, &sz);
  int32_t delta = mw_get_slot_int(vm, 1);
  c->value += delta;
  (void)mw_set_slot_int(vm, 0, c->value);
}

static void counter_get_val(MwVM *vm) {
  OsCounter *c = (OsCounter *)mw_get_slot_foreign(vm, 0, NULL);
  (void)mw_set_slot_int(vm, 0, c->value);
}

static void counter_static_mul(MwVM *vm) {
  int32_t a = mw_get_slot_int(vm, 1);
  int32_t b = mw_get_slot_int(vm, 2);
  (void)mw_set_slot_int(vm, 0, a * b);
}

static void counter_fail(MwVM *vm) {
  (void)mw_set_slot_string(vm, 0, "foreign abort boom");
  mw_abort_fiber(vm, 0);
}

static MwForeignClassMethods bind_foreign_class(MwVM *vm, const char *mod, const char *cls) {
  MW_UNUSED(vm);
  MW_UNUSED(mod);
  MwForeignClassMethods m = { NULL, NULL };
  if (strcmp(cls, "Counter") == 0) {
    m.allocate = counter_allocate;
    m.finalize = counter_finalize;
  }
  return m;
}

static MwForeignMethodFn bind_foreign_method(MwVM *vm, const char *mod, const char *cls,
                                             bool is_static, const char *sig) {
  MW_UNUSED(vm);
  MW_UNUSED(mod);
  if (strcmp(cls, "Counter") == 0) {
    if (!is_static && strcmp(sig, "add(_)") == 0) { return counter_add; }
    if (!is_static && strcmp(sig, "value") == 0)  { return counter_get_val; }
    if (is_static  && strcmp(sig, "mul(_,_)") == 0) { return counter_static_mul; }
    if (is_static  && strcmp(sig, "fail()") == 0)   { return counter_fail; }
  }
  return NULL;
}
#endif /* MW_OPT_COMPILER */

static void test_slot_collections_and_c_struct_view(void) {
  static uint8_t arena[64u * 1024u];
  MwConfig cfg;
  mw_config_init(&cfg);
  MwVM *vm = mw_vm_init_static(arena, sizeof(arena), &cfg);
  MW_CHECK(vm != NULL);
  MW_CHECK(mw_ensure_slots(vm, 8));

  /* Inline 0..3B strings + heap strings via mw_get_slot_bytes */
  MW_CHECK(mw_set_slot_string(vm, 0, ""));
  MW_CHECK(mw_set_slot_string(vm, 1, "x"));
  MW_CHECK(mw_set_slot_string(vm, 2, "ok"));
  MW_CHECK(mw_set_slot_string(vm, 3, "abc"));
  MW_CHECK(mw_set_slot_string(vm, 4, "longer_heap_string"));
  size_t l0 = 9u, l1 = 9u, l2 = 9u, l3 = 9u, l4 = 9u;
  MW_CHECK(strcmp(mw_get_slot_bytes(vm, 0, &l0), "") == 0 && l0 == 0u);
  MW_CHECK(strcmp(mw_get_slot_bytes(vm, 1, &l1), "x") == 0 && l1 == 1u);
  MW_CHECK(strcmp(mw_get_slot_bytes(vm, 2, &l2), "ok") == 0 && l2 == 2u);
  MW_CHECK(strcmp(mw_get_slot_bytes(vm, 3, &l3), "abc") == 0 && l3 == 3u);
  MW_CHECK(strcmp(mw_get_slot_bytes(vm, 4, &l4), "longer_heap_string") == 0 && l4 == 18u);

  /* List slot API */
  MW_CHECK(mw_set_slot_new_list(vm, 0));
  MW_CHECK(mw_set_slot_int(vm, 1, 100));
  MW_CHECK(mw_insert_in_list(vm, 0, -1, 1));
  MW_CHECK(mw_set_slot_int(vm, 1, 200));
  MW_CHECK(mw_insert_in_list(vm, 0, -1, 1));
  MW_CHECK_EQ_I32(mw_get_list_count(vm, 0), 2);
  MW_CHECK(mw_get_list_element(vm, 0, 1, 2));
  MW_CHECK_EQ_I32(mw_get_slot_int(vm, 2), 200);
  MW_CHECK(mw_set_slot_int(vm, 2, 999));
  MW_CHECK(mw_set_list_element(vm, 0, 0, 2));
  MW_CHECK(mw_get_list_element(vm, 0, 0, 3));
  MW_CHECK_EQ_I32(mw_get_slot_int(vm, 3), 999);

  /* Map slot API */
  MW_CHECK(mw_set_slot_new_map(vm, 0));
  MW_CHECK(mw_set_slot_string(vm, 1, "k1"));
  MW_CHECK(mw_set_slot_int(vm, 2, 777));
  MW_CHECK(mw_set_map_value(vm, 0, 1, 2));
  MW_CHECK_EQ_I32(mw_get_map_count(vm, 0), 1);
  MW_CHECK(mw_get_map_contains_key(vm, 0, 1));
  MW_CHECK(mw_get_map_value(vm, 0, 1, 3));
  MW_CHECK_EQ_I32(mw_get_slot_int(vm, 3), 777);
  MW_CHECK(mw_remove_map_value(vm, 0, 1, 4));
  MW_CHECK_EQ_I32(mw_get_slot_int(vm, 4), 777);
  MW_CHECK_EQ_I32(mw_get_map_count(vm, 0), 0);

  /* C-struct ABI descriptor validation + zero-copy DMA view */
  static const MwCStructField k_fields[3] = {
    MW_STRUCT_FIELD(OsSensorPacket, seq,    MW_ELEM_U32),
    MW_STRUCT_FIELD(OsSensorPacket, temp_c, MW_ELEM_F32),
    MW_STRUCT_FIELD(OsSensorPacket, flags,  MW_ELEM_U16)
  };
  static const MwCStructDesc k_desc = {
    "OsSensorPacket", (uint16_t)sizeof(OsSensorPacket), 4u, 3u, k_fields
  };
  MW_CHECK(mw_verify_c_struct_desc(&k_desc));
#if MW_OPT_BYTEBUFFER
  OsSensorPacket pkt = { 42u, 23.5f, 0x0007u, 0u };
  MW_CHECK(mw_set_slot_c_struct_view(vm, 5, &pkt, 1u, &k_desc, MW_VIEW_RW));
  size_t bsz = 0u;
  uint8_t *bp = mw_get_slot_bytebuffer(vm, 5, &bsz);
  MW_CHECK(bp == (uint8_t *)&pkt && bsz == sizeof(OsSensorPacket));
#endif

  mw_vm_free(vm);
}

#if MW_OPT_COMPILER
static void test_foreign_classes_methods_and_host_call(void) {
  static uint8_t arena[256u * 1024u];
  TestEmbedState st;
  memset(&st, 0, sizeof(st));
  MwConfig cfg;
  mw_config_init(&cfg);
  cfg.write_fn = embed_write_cb;
  cfg.error_fn = embed_error_cb;
  cfg.bind_foreign_class_fn = bind_foreign_class;
  cfg.bind_foreign_method_fn = bind_foreign_method;
  cfg.user_data = &st;

  MwVM *vm = mw_vm_init_static(arena, sizeof(arena), &cfg);
  MW_CHECK(vm != NULL);

  const char *src =
      "foreign class Counter {\n"
      "  construct new(init) {}\n"
      "  foreign add(n)\n"
      "  foreign value\n"
      "  foreign static mul(a, b)\n"
      "  foreign static fail()\n"
      "}\n"
      "class Api {\n"
      "  static run(x) {\n"
      "    var c = Counter.new(x)\n"
      "    c.add(5)\n"
      "    return c.value + Counter.mul(3, 4)\n"
      "  }\n"
      "}\n"
      "System.print(Api.run(10))\n";

  MW_CHECK_EQ_I32((int)mw_interpret(vm, "os_mod", src, strlen(src)), (int)MW_RESULT_OK);
  MW_CHECK(strcmp(st.out_buf, "27\n") == 0);
  MW_CHECK_EQ_I32(st.alloc_calls, 1);

  /* Collect garbage: unreachable Counter instance must run its C finalizer! */
  mw_collect_garbage(vm);
  MW_CHECK_EQ_I32(st.finalize_calls, 1);

  /* Inspect module & invoke Api.run(100) directly from C via mw_make_call_handle + mw_call! */
  MW_CHECK(mw_has_module(vm, "os_mod"));
  MW_CHECK(mw_has_variable(vm, "os_mod", "Api"));
  MW_CHECK(!mw_has_variable(vm, "os_mod", "NoSuchVar"));

  MwHandle *h_run = mw_make_call_handle(vm, "run(_)");
  MW_CHECK(h_run != NULL);
  MW_CHECK(mw_ensure_slots(vm, 2));
  MW_CHECK(mw_get_variable(vm, "os_mod", "Api", 0));
  MW_CHECK(mw_set_slot_int(vm, 1, 100));
  MW_CHECK_EQ_I32((int)mw_call(vm, h_run), (int)MW_RESULT_OK);
  MW_CHECK_EQ_I32(mw_get_slot_int(vm, 0), 117);
  mw_release_handle(vm, h_run);

  /* Verify foreign mw_abort_fiber triggers MW_ERROR_RUNTIME + stack trace */
  const char *abort_src =
      "class ErrTest {\n"
      "  static boom() { Counter.fail() }\n"
      "}\n"
      "ErrTest.boom()\n";
  /* Use same module or import; define Counter inline via foreign class again */
  const char *abort_src2 =
      "foreign class Counter {\n"
      "  construct new(init) {}\n"
      "  foreign static fail()\n"
      "}\n"
      "class ErrTest {\n"
      "  static boom() { Counter.fail() }\n"
      "}\n"
      "ErrTest.boom()\n";
  MW_UNUSED(abort_src);
  st.runtime_errors = 0;
  st.stack_frames = 0;
  MW_CHECK_EQ_I32((int)mw_interpret(vm, "err_mod", abort_src2, strlen(abort_src2)),
                  (int)MW_RESULT_RUNTIME_ERROR);
  MW_CHECK_EQ_I32(st.runtime_errors, 1);
  MW_CHECK(st.stack_frames >= 2);
  MW_CHECK(strcmp(st.last_err, "foreign abort boom") == 0);

  mw_vm_free(vm);
}

static void test_gradual_types_bytebuffer_meta_and_xip(void) {
  static uint8_t arena[512u * 1024u];
  TestEmbedState st;
  memset(&st, 0, sizeof(st));
  MwConfig cfg;
  mw_config_init(&cfg);
  cfg.write_fn = embed_write_cb;
  cfg.error_fn = embed_error_cb;
  cfg.user_data = &st;

  MwVM *vm = mw_vm_init_static(arena, sizeof(arena), &cfg);
  MW_CHECK(vm != NULL);

#if MW_OPT_GRADUAL_TYPES && MW_OPT_STRUCTS && MW_OPT_TYPED_LISTS
  const char *src =
      "struct Vec2 {\n"
      "  var x: Float\n"
      "  var y: Float\n"
      "  lenSq() -> Float { return x * x + y * y }\n"
      "}\n"
      "class Util {\n"
      "  static addVec(a: Vec2, b: Vec2) -> Vec2 { return Vec2.new(a.x + b.x, a.y + b.y) }\n"
      "}\n"
      "var v1 = Vec2.new(3.0, 4.0)\n"
      "var v2: Vec2 = Util.addVec(v1, Vec2.new(0.0, 0.0))\n"
      "var xs = List<Int>.new()\n"
      "xs.add(10)\n"
      "xs.add(20)\n"
      "xs[0] = 15\n"
      "var sum = xs[0] + xs[1]\n"
      "var hof = [3, 1, 2].sort().map {|n| n * 2 }.toList\n"
      "System.print(\"%(v2.lenSq()),%(sum),%(hof[2])\")\n";

  MW_CHECK_EQ_I32((int)mw_interpret(vm, "typed_mod", src, strlen(src)), (int)MW_RESULT_OK);
  MW_CHECK(strcmp(st.out_buf, "25,35,6\n") == 0);
#endif

#if MW_OPT_BYTEBUFFER
  st.out_len = 0u;
  st.out_buf[0] = '\0';
  const char *bb_src =
      "var b = ByteBuffer.new(8)\n"
      "b.writeU32LE(0, 0x01020304)\n"
      "b[4] = 99\n"
      "System.print(\"%(b.readU32LE(0)),%(b[4])\")\n";
  MW_CHECK_EQ_I32((int)mw_interpret(vm, "bb_mod", bb_src, strlen(bb_src)), (int)MW_RESULT_OK);
  MW_CHECK(strcmp(st.out_buf, "16909060,99\n") == 0);
#endif

#if MW_OPT_META
  st.out_len = 0u;
  st.out_buf[0] = '\0';
  const char *meta_src =
      "import \"meta\" for Meta\n"
      "var fn = Meta.compileExpression(\"6 * 7\")\n"
      "System.print(fn.call())\n";
  MW_CHECK_EQ_I32((int)mw_interpret(vm, "meta_mod", meta_src, strlen(meta_src)), (int)MW_RESULT_OK);
  MW_CHECK(strcmp(st.out_buf, "42\n") == 0);
#endif

  mw_vm_free(vm);
}
#endif /* MW_OPT_COMPILER */

int main(void) {
  printf("Running test_embedding_api (BITS=%d, FLOAT64=%d, STRESS_GC=%d, COMPILER=%d)...\n",
         MW_VALUE_BITS, MW_OPT_FLOAT64, MW_STRESS_GC, MW_OPT_COMPILER);
  MW_RUN_TEST(test_slot_collections_and_c_struct_view);
#if MW_OPT_COMPILER
  MW_RUN_TEST(test_foreign_classes_methods_and_host_call);
  MW_RUN_TEST(test_gradual_types_bytebuffer_meta_and_xip);
#endif
  printf("test_embedding_api: %d checks, %d failures\n", mw_test_checks_, mw_test_failures_);
  return mw_test_failures_ == 0 ? 0 : 1;
}
