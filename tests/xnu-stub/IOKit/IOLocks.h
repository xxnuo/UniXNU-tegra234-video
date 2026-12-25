#ifndef XNU_STUB_IOKIT_IOLOCKS_H
#define XNU_STUB_IOKIT_IOLOCKS_H

#include <IOKit/IOLib.h>

struct _IOLock;
typedef struct _IOLock IOLock;
typedef int wait_result_t;

enum : int {
    THREAD_UNINT     = 0,
    THREAD_AWAKENED  = 0,
    THREAD_TIMED_OUT = 1,
};

#ifdef __cplusplus
extern "C" {
#endif

IOLock       *IOLockAlloc(void);
void          IOLockFree(IOLock *lock);
void          IOLockLock(IOLock *lock);
void          IOLockUnlock(IOLock *lock);
wait_result_t IOLockSleep(IOLock *lock, void *event, uint32_t interruptible);
wait_result_t IOLockSleepDeadline(IOLock *lock, void *event, AbsoluteTime deadline, uint32_t interruptible);
void          IOLockWakeup(IOLock *lock, void *event, bool oneThread);

#ifdef __cplusplus
}
#endif

#endif /* XNU_STUB_IOKIT_IOLOCKS_H */
