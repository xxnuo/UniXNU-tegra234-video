#ifndef XNU_STUB_IOUSERCLIENT_H
#define XNU_STUB_IOUSERCLIENT_H

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>

enum {
    kIOExternalMethodArgumentsCurrentVersion = 2,
};

struct IOExternalMethodArguments;
typedef IOReturn (*IOExternalMethodAction)(OSObject *target,
                                           void *reference,
                                           IOExternalMethodArguments *arguments);

struct IOExternalMethodDispatch {
    IOExternalMethodAction function;
    uint32_t               checkScalarInputCount;
    uint32_t               checkStructureInputSize;
    uint32_t               checkScalarOutputCount;
    uint32_t               checkStructureOutputSize;
};

struct IOExternalMethodArguments {
    uint32_t            version;
    uint32_t            selector;
    mach_port_t         asyncWakePort;
    io_user_reference_t *asyncReference;
    uint32_t            asyncReferenceCount;
    const uint64_t     *scalarInput;
    uint32_t            scalarInputCount;
    const void         *structureInput;
    uint32_t            structureInputSize;
    IOMemoryDescriptor *structureInputDescriptor;
    uint64_t           *scalarOutput;
    uint32_t            scalarOutputCount;
    void               *structureOutput;
    uint32_t            structureOutputSize;
    IOMemoryDescriptor *structureOutputDescriptor;
    uint32_t            structureOutputDescriptorSize;
};

struct IOExternalMethodArgumentsOpaque;

typedef IOReturn (IOService::*IOTrap)(void *p1, void *p2, void *p3, void *p4, void *p5, void *p6);

struct IOExternalTrap {
    IOService *object;
    IOTrap     func;
};

class IOUserClient : public IOService {
    OSDeclareDefaultStructors(IOUserClient)
public:
    virtual bool initWithTask(task_t owningTask,
                              void *securityToken,
                              UInt32 type,
                              OSDictionary *properties);
    virtual IOReturn clientClose();
    virtual IOReturn externalMethod(uint32_t selector,
                                    IOExternalMethodArguments *arguments,
                                    IOExternalMethodDispatch *dispatch = nullptr,
                                    OSObject *target = nullptr,
                                    void *reference = nullptr);
    virtual IOReturn callExternalMethod(uint32_t selector,
                                        IOExternalMethodArguments *arguments);
    virtual IOReturn registerNotificationPort(mach_port_t port,
                                              UInt32 type,
                                              io_user_reference_t refCon);
    virtual IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP, UInt32 index);
};

class IOUserClient2022 : public IOUserClient {
    OSDeclareDefaultStructors(IOUserClient2022)
public:
    using IOUserClient::externalMethod;
    virtual IOReturn externalMethod(uint32_t selector,
                                    IOExternalMethodArgumentsOpaque *arguments);
};

#endif /* XNU_STUB_IOUSERCLIENT_H */
