#ifndef XNU_STUB_IOSERVICE_H
#define XNU_STUB_IOSERVICE_H

#include <IOKit/IOLib.h>
#include <libkern/c++/OSContainers.h>

class IOUserClient;

class IOService : public OSObject {
    OSDeclareDefaultStructors(IOService)
public:
    using OSObject::init;
    virtual bool init(OSDictionary *dictionary);
    virtual bool attach(IOService *provider);
    virtual void detach(IOService *provider);
    virtual bool start(IOService *provider);
    virtual void stop(IOService *provider);
    virtual bool terminate(IOOptionBits options = 0);
    virtual bool isInactive() const;
    virtual void registerService(IOOptionBits options = 0);
    virtual IOReturn newUserClient(task_t owningTask,
                                   void *securityToken,
                                   UInt32 type,
                                   OSDictionary *properties,
                                   IOUserClient **handler);
    virtual OSIterator *getClientIterator() const;

    bool setProperty(const char *aKey, OSObject *anObject);
    bool setProperty(const char *aKey, const char *aString);
    bool setProperty(const char *aKey, unsigned long long aValue, unsigned int aNumberOfBits);
    OSObject *getProperty(const char *aKey) const;

    static IOService    *getPlatform();
    static IOService    *getResourceService();
    static OSDictionary *serviceMatching(const char *className, OSDictionary *table = nullptr);
    static IOService    *waitForMatchingService(OSDictionary *matching, uint64_t timeout = ~0ULL);
};

#endif /* XNU_STUB_IOSERVICE_H */
