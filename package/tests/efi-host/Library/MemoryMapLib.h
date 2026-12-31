// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
typedef uint8_t UINT8;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef char CHAR8;
typedef size_t UINTN;
typedef int BOOLEAN;
#define STATIC static
#define CONST const
#define VOID void
#define OUT
#define TRUE 1
#define FALSE 0
#define MAX_UINT64 UINT64_MAX
#define EFI_PAGE_SIZE 4096
#define ARRAY_SIZE(x) (sizeof(x)/sizeof((x)[0]))
#define MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT 128
#define MAX_MEMORY_REGION_NAME_LENGTH 32
enum { NoHob, AddMem, AddDev, HobOnlyNoCacheSetting };
enum { MEM_RES, SYS_MEM, MMAP_IO, SYS_MEM_CAP, UNCACHEABLE, WRITE_BACK_XN, UNCACHED_UNBUFFERED_XN,
    NS_DEVICE, WRITE_BACK, WRITE_THROUGH_XN, INITIALIZED };
enum { Reserv, EfiLoaderCode, EfiLoaderData, BsCode, BsData, RtCode, RtData, Conv, MmIO };
#define EfiConventionalMemory Conv
#define EfiBootServicesCode BsCode
#define EfiBootServicesData BsData
typedef struct {
    CHAR8 Name[32]; UINT64 Address, Length; UINT32 HobOption, ResourceType, ResourceAttribute, MemoryType, ArmAttributes;
} EFI_MEMORY_REGION_DESCRIPTOR;
typedef struct { UINT32 Type; UINT64 PhysicalStart, VirtualStart, NumberOfPages, Attribute; } EFI_MEMORY_DESCRIPTOR;
static inline UINT64 ReadUnaligned64(const UINT64 *p) { UINT64 v; memcpy(&v, p, 8); return v; }
static inline void WriteUnaligned64(UINT64 *p, UINT64 v) { memcpy(p,&v,8); }
