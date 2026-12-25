#ifndef XNU_STUB_IODEVICEMEMORY_H
#define XNU_STUB_IODEVICEMEMORY_H

#include <IOKit/IOMemoryDescriptor.h>

class IODeviceMemory : public IOMemoryDescriptor {
    OSDeclareDefaultStructors(IODeviceMemory)
public:
    static IODeviceMemory *withRange(IOPhysicalAddress start, IOByteCount length);
};

#endif /* XNU_STUB_IODEVICEMEMORY_H */
