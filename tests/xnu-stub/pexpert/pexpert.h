#ifndef XNU_STUB_PEXPERT_H
#define XNU_STUB_PEXPERT_H

#include <IOKit/IOLib.h>

#ifdef __cplusplus
extern "C" {
#endif

Boolean PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);

#ifdef __cplusplus
}
#endif

#endif /* XNU_STUB_PEXPERT_H */
