#ifndef XNU_STUB_IOMEMORYDESCRIPTOR_H
#define XNU_STUB_IOMEMORYDESCRIPTOR_H

#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>

class IOMemoryMap : public OSObject {
    OSDeclareDefaultStructors(IOMemoryMap)
public:
    virtual mach_vm_address_t getAddress();
    virtual vm_offset_t       getVirtualAddress();
};

class IOMemoryDescriptor : public OSObject {
    OSDeclareDefaultStructors(IOMemoryDescriptor)
public:
    static IOMemoryDescriptor *withAddressRange(mach_vm_address_t address,
                                                mach_vm_size_t length,
                                                IOOptionBits options,
                                                task_t task);
    virtual IOReturn          prepare(IOOptionBits forDirection = kIODirectionInOut);
    virtual IOReturn          complete(IOOptionBits forDirection = kIODirectionInOut);
    virtual IOMemoryMap      *map(IOOptionBits options = 0);
    virtual IOMemoryMap      *createMappingInTask(task_t intoTask,
                                                  mach_vm_address_t atAddress,
                                                  IOOptionBits options,
                                                  mach_vm_size_t offset = 0,
                                                  mach_vm_size_t length = 0);
    virtual IOPhysicalAddress getPhysicalSegment(IOByteCount offset,
                                                 IOByteCount *length,
                                                 IOOptionBits options = 0);
    virtual IOByteCount       getLength() const;
};

#endif /* XNU_STUB_IOMEMORYDESCRIPTOR_H */
