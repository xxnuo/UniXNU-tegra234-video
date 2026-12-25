#ifndef XNU_STUB_IOBUFFERMEMORYDESCRIPTOR_H
#define XNU_STUB_IOBUFFERMEMORYDESCRIPTOR_H

#include <IOKit/IOMemoryDescriptor.h>

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
    OSDeclareDefaultStructors(IOBufferMemoryDescriptor)
public:
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t inTask,
                                                       IOOptionBits options,
                                                       vm_size_t capacity,
                                                       vm_offset_t alignment = 1);
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t inTask,
                                                            IOOptionBits options,
                                                            mach_vm_size_t capacity,
                                                            mach_vm_address_t physicalMask);
    virtual void *getBytesNoCopy();
};

#endif /* XNU_STUB_IOBUFFERMEMORYDESCRIPTOR_H */
