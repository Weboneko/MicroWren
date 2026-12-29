#include "compiler/mw_compiler.h"
#include "mw_test.h"

#if MW_OPT_COMPILER

static char g_out_buf[1024];
static size_t g_out_len = 0u;

static void capture_write(MwVM *vm, const char *text, size_t len) {
  MW_UNUSED(vm);
  if (g_out_len + len < sizeof(g_out_buf)) {
    memcpy(g_out_buf + g_out_len, text, len);
    g_out_len += len;
    g_out_buf[g_out_len] = '\0';
  }
}

static MwResult run_wren_snippet(const char *src) {
  static uint8_t arena[131072];
  MwConfig cfg;
  mw_config_init(&cfg);
  cfg.write_fn = capture_write;
  g_out_len = 0u;
  g_out_buf[0] = '\0';

  MwVM *vm = mw_vm_init_static(arena, sizeof(arena), &cfg);
  if (vm == NULL) {
    return MW_RESULT_OUT_OF_MEMORY;
  }
  MwResult res = mw_interpret(vm, "test", src, strlen(src));
  mw_vm_free(vm);
  return res;
}

static void test_untyped_wren_basics_and_loops(void) {
  const char *src =
      "var sum = 0\n"
      "for (i in 0...100) {\n"
      "  sum = sum + i\n"
      "}\n"
      "System.print(sum)\n"
      "var xs = [10, 20, 30]\n"
      "xs.add(40)\n"
      "var total = 0\n"
      "for (x in xs) { total = total + x }\n"
      "System.print(total)\n"
      "var m = {\"a\": 7, \"b\": 35}\n"
      "System.print(m[\"a\"] + m[\"b\"])\n"
      "System.print(\"hi %(sum)!\")\n";

  MW_CHECK_EQ_U32(run_wren_snippet(src), MW_RESULT_OK);
  MW_CHECK(strcmp(g_out_buf, "4950\n100\n42\nhi 4950!\n") == 0);
}

#if MW_OPT_GRADUAL_TYPES && MW_OPT_STRUCTS
static void test_gradual_types_and_strict_mode(void) {
  /* #!strict typed Int loop, Float math, Bool, and contextual `struct Vec3`! */
  const char *src =
      "#!strict\n"
      "struct Vec3 {\n"
      "  var x: Float\n"
      "  var y: Float\n"
      "  var z: Float\n"
      "}\n"
      "var acc: Int = 0\n"
      "for (i: Int in 0...50) {\n"
      "  acc = acc + i\n"
      "}\n"
      "System.print(acc)\n"
      "var v: Vec3 = Vec3.new(1.5, 2.5, 3.0)\n"
      "v.x = v.x + 0.5\n"
      "var s: Float = v.x + v.y + v.z\n"
      "System.print(s)\n";

  MW_CHECK_EQ_U32(run_wren_snippet(src), MW_RESULT_OK);
  MW_CHECK(strcmp(g_out_buf, "1225\n7.5\n") == 0);

  /* #!strict MUST reject uninitialized/untyped `var x` */
  const char *bad_strict =
      "#!strict\n"
      "var x\n";
  MW_CHECK_EQ_U32(run_wren_snippet(bad_strict), MW_RESULT_COMPILE_ERROR);

  /* Untyped Wren can STILL use `struct` as a normal variable name! */
  const char *contextual_struct =
      "var struct = 99\n"
      "System.print(struct)\n";
  MW_CHECK_EQ_U32(run_wren_snippet(contextual_struct), MW_RESULT_OK);
  MW_CHECK(strcmp(g_out_buf, "99\n") == 0);
}
#endif

static void test_control_flow_short_circuit_and_ternary(void) {
  const char *src =
      "var a = 0\n"
      "var i = 0\n"
      "while (i < 10) {\n"
      "  i = i + 1\n"
      "  if (i == 5) continue\n"
      "  if (i == 8) break\n"
      "  a = a + i\n"
      "}\n"
      "System.print(a)\n"
      "System.print(false || \"fallback\")\n"
      "System.print(1 && 2)\n"
      "System.print(a > 10 ? \"big\" : \"small\")\n";

  MW_CHECK_EQ_U32(run_wren_snippet(src), MW_RESULT_OK);
  /* 1 + 2 + 3 + 4 + 6 + 7 = 23 */
  MW_CHECK(strcmp(g_out_buf, "23\nfallback\n2\nbig\n") == 0);
}

static void test_classes_inheritance_and_operators(void) {
  const char *src =
      "class Vec2 {\n"
      "  construct new(x, y) {\n"
      "    _x = x\n"
      "    _y = y\n"
      "  }\n"
      "  x { _x }\n"
      "  y { _y }\n"
      "  x=(v) { _x = v }\n"
      "  +(other) { Vec2.new(_x + other.x, _y + other.y) }\n"
      "  sum() { _x + _y }\n"
      "}\n"
      "class Vec2Plus is Vec2 {\n"
      "  construct new(x, y, z) {\n"
      "    super.new(x, y)\n"
      "    _z = z\n"
      "  }\n"
      "  sum() { super.sum() + _z }\n"
      "}\n"
      "class Fib {\n"
      "  static get(n) {\n"
      "    if (n < 2) return n\n"
      "    return Fib.get(n - 1) + Fib.get(n - 2)\n"
      "  }\n"
      "}\n"
      "var a = Vec2.new(3, 4)\n"
      "a.x = 10\n"
      "var b = Vec2.new(5, 6)\n"
      "var c = a + b\n"
      "System.print(c.sum())\n"
      "var p = Vec2Plus.new(1, 2, 3)\n"
      "System.print(p.sum())\n"
      "System.print(p is Vec2)\n"
      "System.print(Fib.get(10))\n";

  MW_CHECK_EQ_U32(run_wren_snippet(src), MW_RESULT_OK);
  MW_CHECK(strcmp(g_out_buf, "25\n6\ntrue\n55\n") == 0);
}

static void test_closures_and_upvalues(void) {
  const char *src =
      "class Counter {\n"
      "  static make(start) {\n"
      "    var n = start\n"
      "    return Fn.new {\n"
      "      n = n + 1\n"
      "      return n\n"
      "    }\n"
      "  }\n"
      "}\n"
      "var add1 = Fn.new { |x| x + 1 }\n"
      "System.print(add1.call(41))\n"
      "var c = Counter.make(10)\n"
      "System.print(c.call())\n"
      "System.print(c.call())\n"
      "System.print(c.call())\n";

  MW_CHECK_EQ_U32(run_wren_snippet(src), MW_RESULT_OK);
  MW_CHECK(strcmp(g_out_buf, "42\n11\n12\n13\n") == 0);
}

static void test_typed_methods_and_guards(void) {
  const char *src =
      "class MathFast {\n"
      "  static sumLoop(n: Int) -> Int {\n"
      "    var acc: Int = 0\n"
      "    for (i: Int in 0...n) {\n"
      "      acc = acc + i\n"
      "    }\n"
      "    return acc\n"
      "  }\n"
      "}\n"
      "System.print(MathFast.sumLoop(100))\n";

  MW_CHECK_EQ_U32(run_wren_snippet(src), MW_RESULT_OK);
  MW_CHECK(strcmp(g_out_buf, "4950\n") == 0);

  /* Passing a String to an `Int`-annotated method MUST fail cleanly at boundary! */
  const char *bad_call =
      "class MathFast {\n"
      "  static inc(n: Int) -> Int { return n + 1 }\n"
      "}\n"
      "MathFast.inc(\"oops\")\n";
  MW_CHECK_EQ_U32(run_wren_snippet(bad_call), MW_RESULT_RUNTIME_ERROR);
}

int main(void) {
  printf("Running test_compiler (BITS=%d, FLOAT64=%d, STRESS_GC=%d)...\n",
         MW_VALUE_BITS, MW_OPT_FLOAT64, MW_STRESS_GC);
  MW_RUN_TEST(test_untyped_wren_basics_and_loops);
#if MW_OPT_GRADUAL_TYPES && MW_OPT_STRUCTS
  MW_RUN_TEST(test_gradual_types_and_strict_mode);
#endif
  MW_RUN_TEST(test_control_flow_short_circuit_and_ternary);
  MW_RUN_TEST(test_classes_inheritance_and_operators);
  MW_RUN_TEST(test_closures_and_upvalues);
  MW_RUN_TEST(test_typed_methods_and_guards);
  printf("test_compiler: %d checks, %d failures\n", mw_test_checks_, mw_test_failures_);
  return mw_test_failures_ == 0 ? 0 : 1;
}

#else
int main(void) {
  printf("test_compiler: skipped (MW_OPT_COMPILER=0)\n");
  return 0;
}
#endif
