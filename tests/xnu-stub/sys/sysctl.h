#ifndef XNU_STUB_SYS_SYSCTL_H
#define XNU_STUB_SYS_SYSCTL_H

#include <stddef.h>
#include <stdint.h>

struct sysctl_oid;
struct sysctl_oid_list {
    struct sysctl_oid *slh_first;
};

struct sysctl_req {
    void  *oldptr;
    size_t oldlen;
    size_t oldidx;
    void  *newptr;
    size_t newlen;
    size_t newidx;
};

struct sysctl_oid {
    struct sysctl_oid_list *oid_parent;
    struct {
        struct sysctl_oid *sle_next;
    } oid_link;
    int         oid_number;
    int         oid_kind;
    void       *oid_arg1;
    int         oid_arg2;
    const char *oid_name;
    int       (*oid_handler)(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req);
    const char *oid_fmt;
    const char *oid_descr;
    int         oid_version;
    int         oid_refcnt;
};

enum {
    OID_AUTO           = -1,
    SYSCTL_OID_VERSION = 1,
    CTLTYPE_INT        = 2,
    CTLFLAG_RD         = 0x80000000u,
    CTLFLAG_WR         = 0x40000000u,
    CTLFLAG_RW         = (CTLFLAG_RD | CTLFLAG_WR),
    CTLFLAG_LOCKED     = 0x00800000u,
    CTLFLAG_OID2       = 0x00400000u,
};

#ifdef __cplusplus
extern "C" {
#endif

extern struct sysctl_oid_list sysctl__kern_children;
int  sysctl_handle_int(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req);
void sysctl_register_oid(struct sysctl_oid *oidp);

#ifdef __cplusplus
}
#endif

#endif /* XNU_STUB_SYS_SYSCTL_H */
