#ifndef XNU_STUB_KERN_THREAD_H
#define XNU_STUB_KERN_THREAD_H

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>

struct thread;
typedef struct thread *thread_t;
typedef void (*thread_continue_t)(void *param, wait_result_t wr);

#ifdef __cplusplus
extern "C" {
#endif

thread_t      current_thread(void);
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void          thread_deallocate(thread_t thread);
kern_return_t thread_terminate(thread_t thread);

#ifdef __cplusplus
}
#endif

#endif /* XNU_STUB_KERN_THREAD_H */
