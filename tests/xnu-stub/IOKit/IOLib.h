#ifndef XNU_STUB_IOKIT_IOLIB_H
#define XNU_STUB_IOKIT_IOLIB_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef int      IOReturn;
typedef int      kern_return_t;
typedef uint32_t IOOptionBits;
typedef uint64_t IOByteCount;
typedef uint64_t IOPhysicalAddress;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef uintptr_t vm_offset_t;
typedef uintptr_t vm_size_t;
typedef uint32_t UInt32;
typedef uint64_t io_user_reference_t;
typedef uint32_t mach_port_t;
typedef uint32_t mach_port_name_t;
typedef void    *task_t;
typedef void    *ipc_space_t;
typedef uint64_t AbsoluteTime;
typedef bool     Boolean;

enum : IOReturn {
    KERN_SUCCESS          = 0,
    kIOReturnSuccess      = 0,
    kIOReturnError        = -536870212,
    kIOReturnNoMemory     = -536870211,
    kIOReturnNoResources  = -536870210,
    kIOReturnBadArgument  = -536870206,
    kIOReturnUnsupported  = -536870201,
    kIOReturnIOError      = -536870198,
    kIOReturnTimeout      = -536870186,
    kIOReturnNotReady     = -536870184,
    kIOReturnNotPermitted = -536870174,
    kIOReturnNotFound     = -536870160,
};

enum : IOOptionBits {
    kIODirectionInOut             = 0x00000003u,
    kIOMemoryPageable             = 0x00000004u,
    kIOMemoryPhysicallyContiguous = 0x00000010u,
    kIOMemoryKernelUserShared     = 0x00001000u,
    kIOMemoryMapperNone           = 0x00000800u,
    kIOMapAnywhere                = 0x00000001u,
    kIOMapDefaultCache            = 0x00000000u,
    kIOMapInhibitCache            = 0x00000100u,
    kIOServiceSynchronous         = 0x00000004u,
};

enum : uint32_t {
    kMillisecondScale = 1000000u,
};

#ifdef __cplusplus
extern "C" {
#endif

extern task_t    kernel_task;
extern vm_size_t page_size;

task_t   current_task(void);
void     IOLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void     IODelay(unsigned microseconds);
void     IOSleep(unsigned milliseconds);
void    *IOMalloc(vm_size_t size);
void     IOFree(void *address, vm_size_t size);
bool     OSCompareAndSwapPtr(void *oldVal, void *newVal, void *volatile *addr);
uint64_t mach_absolute_time(void);
void     nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
void     absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
void     clock_interval_to_deadline(uint32_t interval, uint32_t scale_factor, AbsoluteTime *result);

#ifdef __cplusplus
}
#endif

#endif /* XNU_STUB_IOKIT_IOLIB_H */
