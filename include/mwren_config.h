#ifndef MWREN_CONFIG_H
#define MWREN_CONFIG_H

/*
 * MicroWren compile-time configuration.
 *
 * Override any option via compiler flags (e.g. -DMW_VALUE_BITS=64) or by
 * defining MW_USER_CONFIG_HEADER to a custom header path.
 */

#ifdef MW_USER_CONFIG_HEADER
#include MW_USER_CONFIG_HEADER
#endif

/* Value width in bits:
 *   32 = 32-bit LSB-tagged arena-offset values (int31 + inline 0..3B strings + RAM/ROM offsets)
 *   64 = 64-bit IEEE-754 NaN-boxed double (upstream Wren 0.4 Num compatibility)
 */
#ifndef MW_VALUE_BITS
#define MW_VALUE_BITS 32
#endif

#if (MW_VALUE_BITS != 32) && (MW_VALUE_BITS != 64)
#error "MW_VALUE_BITS must be 32 or 64"
#endif

/* Floating-point backing precision for non-int31 numbers in 32-bit mode:
 *   0 = IEEE-754 single precision (float, 4 bytes; lossless INT32/UINT32 subtypes still exact)
 *   1 = IEEE-754 double precision (double, 8 bytes; always 1 when MW_VALUE_BITS == 64)
 */
#ifndef MW_OPT_FLOAT64
#if MW_VALUE_BITS == 64
#define MW_OPT_FLOAT64 1
#else
#define MW_OPT_FLOAT64 0
#endif
#endif

#if (MW_VALUE_BITS == 64) && (MW_OPT_FLOAT64 == 0)
#error "MW_VALUE_BITS == 64 requires MW_OPT_FLOAT64 == 1"
#endif

/* Inline 0..3-byte immediate strings in 32-bit value mode (0 heap allocs for short strings). */
#ifndef MW_OPT_INLINE_STR
#if MW_VALUE_BITS == 32
#define MW_OPT_INLINE_STR 1
#else
#define MW_OPT_INLINE_STR 0
#endif
#endif

/* Gradual optional static types (#!strict, Int/U32/U8/Float/Bool/T?, dual-entry guards). */
#ifndef MW_OPT_GRADUAL_TYPES
#define MW_OPT_GRADUAL_TYPES 1
#endif

/* Unboxed value structs (struct Name { ... }). */
#ifndef MW_OPT_STRUCTS
#if MW_OPT_GRADUAL_TYPES
#define MW_OPT_STRUCTS 1
#else
#define MW_OPT_STRUCTS 0
#endif
#endif

/* Typed homogeneous collections (List<Int>, List<Float>, List<U8>, List<Struct>). */
#ifndef MW_OPT_TYPED_LISTS
#if MW_OPT_GRADUAL_TYPES
#define MW_OPT_TYPED_LISTS 1
#else
#define MW_OPT_TYPED_LISTS 0
#endif
#endif

/* Include the on-target single-pass register compiler (0 = VM-only for .mwb XIP bytecode). */
#ifndef MW_OPT_COMPILER
#define MW_OPT_COMPILER 1
#endif

/* Include compiler peephole/fusion optimizations on target (host mwren-cc always optimizes). */
#ifndef MW_OPT_COMPILER_PEEP
#define MW_OPT_COMPILER_PEEP 1
#endif

/* Include linear-time .mwb bytecode verifier (set 0 only for cryptographically signed Flash). */
#ifndef MW_OPT_MWB_VERIFY
#define MW_OPT_MWB_VERIFY 1
#endif

/* Include full Wren Fiber (coroutine) support. */
#ifndef MW_OPT_FIBERS
#define MW_OPT_FIBERS 1
#endif

/* Include MCU-oriented ByteBuffer core class for zero-copy binary/DMA I/O. */
#ifndef MW_OPT_BYTEBUFFER
#define MW_OPT_BYTEBUFFER 1
#endif

/* Include Wren Meta module (requires MW_OPT_COMPILER == 1). */
#ifndef MW_OPT_META
#if MW_OPT_COMPILER
#define MW_OPT_META 1
#else
#define MW_OPT_META 0
#endif
#endif

#if MW_OPT_META && !MW_OPT_COMPILER
#error "MW_OPT_META requires MW_OPT_COMPILER == 1"
#endif

/* Include Wren Random module. */
#ifndef MW_OPT_RANDOM
#define MW_OPT_RANDOM 1
#endif

/* Include transcendental libm math methods (sin/cos/tan/log/exp/pow/atan/cbrt). */
#ifndef MW_OPT_NUM_MATH
#define MW_OPT_NUM_MATH 1
#endif

/* Preserve debug line tables and stack trace metadata. */
#ifndef MW_OPT_DEBUG_NAMES
#define MW_OPT_DEBUG_NAMES 1
#endif

/* VM dispatch backend:
 *   0 = MW_DISPATCH_SWITCH   (strict C99 switch; best for ARM Cortex-M0+ & M4/M33 -Os TBH)
 *   1 = MW_DISPATCH_GOTO     (computed-goto .rodata table; great for GCC, M7, RV32, ESP32)
 *   2 = MW_DISPATCH_TAILCALL (Clang preserve_none + musttail; fastest on modern Clang 64-bit)
 */
#define MW_DISPATCH_SWITCH   0
#define MW_DISPATCH_GOTO     1
#define MW_DISPATCH_TAILCALL 2

#ifndef MW_DISPATCH_MODE
#if defined(__clang__) && defined(__has_attribute) && !defined(__SANITIZE_ADDRESS__)
#if __has_attribute(musttail) && __has_attribute(preserve_none) && \
    (!defined(__has_feature) || !__has_feature(address_sanitizer)) && \
    (defined(__x86_64__) || defined(__aarch64__))
#define MW_DISPATCH_MODE MW_DISPATCH_TAILCALL
#endif
#endif
#endif

#ifndef MW_DISPATCH_MODE
#if defined(__ARM_ARCH_6M__) || defined(__ARM_ARCH_8M_BASE__)
#define MW_DISPATCH_MODE MW_DISPATCH_SWITCH
#elif (defined(__ARM_ARCH_7M__) || defined(__ARM_ARCH_7EM__) || \
       defined(__ARM_ARCH_8M_MAIN__)) && defined(__OPTIMIZE_SIZE__)
#define MW_DISPATCH_MODE MW_DISPATCH_SWITCH
#elif defined(__riscv) && defined(__OPTIMIZE_SIZE__)
#define MW_DISPATCH_MODE MW_DISPATCH_SWITCH
#elif defined(__XTENSA__) && defined(__OPTIMIZE_SIZE__)
#define MW_DISPATCH_MODE MW_DISPATCH_SWITCH
#elif defined(__GNUC__) || defined(__clang__)
#define MW_DISPATCH_MODE MW_DISPATCH_GOTO
#else
#define MW_DISPATCH_MODE MW_DISPATCH_SWITCH
#endif
#endif

/* Global direct-mapped Method Lookup Cache size = (1 << MW_MLC_BITS) * 8 bytes.
 * Default 6 => 64 entries = 512 bytes; set 5 (256 bytes) for 4 KB SRAM MCUs.
 */
#ifndef MW_MLC_BITS
#define MW_MLC_BITS 6
#endif
#define MW_MLC_SIZE (1u << MW_MLC_BITS)
#define MW_MLC_MASK (MW_MLC_SIZE - 1u)

/* Maximum simultaneously mounted ROM/.mwb images (Seg 0 = core ROM; 1..N-1 = user images).
 * Must be in [2, 32].
 */
#ifndef MW_MAX_ROM_IMAGES
#define MW_MAX_ROM_IMAGES 32
#endif

#if (MW_MAX_ROM_IMAGES < 2) || (MW_MAX_ROM_IMAGES > 32)
#error "MW_MAX_ROM_IMAGES must be between 2 and 32"
#endif

/* Fixed GC gray stack capacity in entries (4 bytes per entry). Overflow falls back to linear scan. */
#ifndef MW_GC_GRAY_STACK_SIZE
#define MW_GC_GRAY_STACK_SIZE 64
#endif

/* Fixed temp root stack capacity (MwValue slots). */
#ifndef MW_MAX_TEMP_ROOTS
#define MW_MAX_TEMP_ROOTS 32
#endif

/* Optional linker placement hooks for hot VM loop (ITCM/IRAM), dispatch tables
 * (DRAM on Xtensa SPI-Flash XIP), and Flash ROM data. */
#ifndef MW_HOT_FUNC
#if defined(__XTENSA__) && defined(IRAM_ATTR)
#define MW_HOT_FUNC IRAM_ATTR
#else
#define MW_HOT_FUNC
#endif
#endif

#ifndef MW_DISPATCH_TABLE_ATTR
#if defined(__XTENSA__) && defined(DRAM_ATTR)
#define MW_DISPATCH_TABLE_ATTR DRAM_ATTR
#else
#define MW_DISPATCH_TABLE_ATTR
#endif
#endif

#ifndef MW_ROM_SECTION
#define MW_ROM_SECTION
#endif

/* Stress-test mode: trigger full compacting GC with forced relocation on every allocation. */
#ifndef MW_STRESS_GC
#define MW_STRESS_GC 0
#endif

/* Fault-injection mode: enable deterministic allocation-countdown OOM testing. */
#ifndef MW_OPT_OOM_INJECT
#define MW_OPT_OOM_INJECT 0
#endif

/* Internal assertions. */
#ifndef MW_OPT_ASSERT
#ifndef NDEBUG
#define MW_OPT_ASSERT 1
#else
#define MW_OPT_ASSERT 0
#endif
#endif

#endif /* MWREN_CONFIG_H */
