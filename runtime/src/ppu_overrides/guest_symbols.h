#pragma once

// The overrides and their test name guest functions by their address in BLJS10188. For another release this header maps
// those names to the functions with the same code there, so one source serves every release. The build defines
// TOX2_TARGET_<title ID> for the release whose generated code the objects are linked with.
//
// The *_SITE macros translate a code address inside a function: the bodies are the same, so all addresses of one
// function move by the same distance. The *_TOC_* values are offsets from r2, whose layout differs per release.

#if defined(TOX2_TARGET_BLJS10188)

#define ATRAC_SITE(addr) (addr)
#define DLC_CHECK_SITE(addr) (addr)
#define ATRAC_TOC_ALLOCATOR 0x2694ull
#define ATRAC_TOC_CHANNEL_TABLE 0x2698ull

#elif defined(TOX2_TARGET_BLUS31397)

#define ATRAC_SITE(addr) ((addr) + 0x1256cu)
#define DLC_CHECK_SITE(addr) ((addr) + 0xa168u)
#define ATRAC_TOC_ALLOCATOR 0x2984ull
#define ATRAC_TOC_CHANNEL_TABLE 0x2988ull

#define fn_001da10c fn_001e2064
#define fn_002bc734 fn_002c9580
#define fn_002f6c84 fn_002ffe24
#define fn_003048e4 fn_0030da84
#define fn_00306724 fn_0030fd14
#define fn_003cd424 fn_003d73bc
#define fn_00522b44 fn_0052ccac
#define fn_00523fb8 fn_0052e120
#define fn_005333d8 fn_0053d540
#define fn_0053c81c fn_0054699c
#define fn_00954a08 fn_00966f74
#define fn_00955eb8 fn_00968424
#define fn_00955f50 fn_009684bc
#define fn_00956a00 fn_00968f6c
#define fn_00985a08 fn_00997f70
#define fn_009b4088 fn_009c65f0
#define fn_002bc734_generated fn_002c9580_generated
#define fn_002f6c84_generated fn_002ffe24_generated
#define fn_003048e4_generated fn_0030da84_generated
#define fn_00306724_generated fn_0030fd14_generated
#define fn_003cd424_generated fn_003d73bc_generated
#define imp_00c90028 imp_00ca2c68
#define imp_00c90048 imp_00ca2c88
#define imp_00c90068 imp_00ca2ca8
#define imp_00c90088 imp_00ca2cc8
#define imp_00c900a8 imp_00ca2ce8
#define imp_00c900c8 imp_00ca2d08
#define imp_00c900e8 imp_00ca2d28
#define imp_00c90108 imp_00ca2d48
#define imp_00c90128 imp_00ca2d68
#define imp_00c90148 imp_00ca2d88
#define imp_00c90168 imp_00ca2da8
#define imp_00c90188 imp_00ca2dc8
#define imp_00c901a8 imp_00ca2de8
#define imp_00c901c8 imp_00ca2e08
#define imp_00c901e8 imp_00ca2e28
#define imp_00c908e8 imp_00ca3528

#else
#error "define TOX2_TARGET_<title ID>"
#endif
