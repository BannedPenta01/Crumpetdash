/*
 * Minimal KHR platform headers for Android NDK API 29 compatibility.
 */
#ifndef KHR_KHRPLATFORM_H
#define KHR_KHRPLATFORM_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>

/* KHR types */
typedef int32_t khronos_int32_t;
typedef uint32_t khronos_uint32_t;
typedef int64_t khronos_int64_t;
typedef uint64_t khronos_uint64_t;
typedef int32_t khronos_intptr_t;
typedef uint32_t khronos_uintptr_t;
typedef signed char khronos_int8_t;
typedef unsigned char khronos_uint8_t;
typedef short khronos_int16_t;
typedef unsigned short khronos_uint16_t;
typedef int khronos_int32_t;
typedef unsigned int khronos_uint32_t;
typedef long long khronos_int64_t;
typedef unsigned long long khronos_uint64_t;

#define KHRONOS_APIENTRY
#define KHRONOS_APICALL
#define KHRONOS_APIATTRIBUTES

#ifdef __cplusplus
}
#endif

#endif /* KHR_KHRPLATFORM_H */
