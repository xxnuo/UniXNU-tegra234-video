#ifndef XNU_STUB_IOSHAREDDATAQUEUE_H
#define XNU_STUB_IOSHAREDDATAQUEUE_H

#include <IOKit/IOMemoryDescriptor.h>

class IOSharedDataQueue : public OSObject {
    OSDeclareDefaultStructors(IOSharedDataQueue)
public:
    static IOSharedDataQueue *withCapacity(UInt32 size);
    virtual IOMemoryDescriptor *getMemoryDescriptor();
    virtual Boolean enqueue(void *data, UInt32 dataSize);
    virtual void setNotificationPort(mach_port_t port);
};

#endif /* XNU_STUB_IOSHAREDDATAQUEUE_H */
