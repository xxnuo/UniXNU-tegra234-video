#ifndef XNU_STUB_OSCONTAINERS_H
#define XNU_STUB_OSCONTAINERS_H

#include <libkern/c++/OSMetaClass.h>

class OSString : public OSObject {
    OSDeclareDefaultStructors(OSString)
public:
    static OSString *withCString(const char *cString);
    const char *getCStringNoCopy() const;
};

class OSNumber : public OSObject {
    OSDeclareDefaultStructors(OSNumber)
public:
    static OSNumber *withNumber(unsigned long long value, unsigned int numberOfBits);
};

class OSArray : public OSObject {
    OSDeclareDefaultStructors(OSArray)
public:
    static OSArray *withCapacity(unsigned int capacity);
    bool setObject(const OSMetaClassBase *anObject);
};

class OSDictionary : public OSObject {
    OSDeclareDefaultStructors(OSDictionary)
public:
    static OSDictionary *withCapacity(unsigned int capacity);
    bool setObject(const char *aKey, const OSMetaClassBase *anObject);
};

class OSIterator : public OSObject {
    OSDeclareDefaultStructors(OSIterator)
public:
    virtual OSObject *getNextObject();
};

#endif /* XNU_STUB_OSCONTAINERS_H */
