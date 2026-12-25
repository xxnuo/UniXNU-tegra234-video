#ifndef XNU_STUB_OSMETACLASS_H
#define XNU_STUB_OSMETACLASS_H

#include <stddef.h>
#include <stdint.h>

class OSMetaClassBase;

class OSMetaClass {
public:
    OSMetaClass(const char *inClassName, const OSMetaClass *inSuperClass, unsigned int inClassSize);
    virtual ~OSMetaClass();
    const char *getClassName() const;
    static void *preModLoad(const char *kmodName);
    static int   postModLoad(void *loadHandle);
};

class OSMetaClassBase {
public:
    virtual ~OSMetaClassBase();
    virtual void retain() const;
    virtual void release() const;
    virtual const OSMetaClass *getMetaClass() const;
    static OSMetaClassBase *safeMetaCast(const OSMetaClassBase *anObject, const OSMetaClass *toMeta);
};

class OSObject : public OSMetaClassBase {
public:
    static const OSMetaClass *const metaClass;
    static const OSMetaClass gMetaClass;
    virtual bool init();
    virtual void free();
    static void *operator new(size_t size);
    static void  operator delete(void *mem, size_t size);
};

#define OSDeclareDefaultStructors(className)                                  \
public:                                                                       \
    static const OSMetaClass gMetaClass;                                      \
    static const OSMetaClass *const metaClass;                                \
    virtual const OSMetaClass *getMetaClass() const override;                 \
    className();                                                              \
    virtual ~className();                                                     \
private:

#define OSDefineMetaClassAndStructors(className, superclassName)              \
    const OSMetaClass className::gMetaClass(#className,                       \
                                            &superclassName::gMetaClass,      \
                                            sizeof(className));               \
    const OSMetaClass *const className::metaClass = &className::gMetaClass;   \
    const OSMetaClass *className::getMetaClass() const {                      \
        return &className::gMetaClass;                                        \
    }                                                                         \
    className::className() {}                                                 \
    className::~className() {}

#define OSTypeAlloc(type) ((type *) new type)
#define OSDynamicCast(type, inst) ((type *) OSMetaClassBase::safeMetaCast((inst), &type::gMetaClass))
#define OSSafeReleaseNULL(inst) do { if ((inst) != nullptr) { (inst)->release(); (inst) = nullptr; } } while (0)

#endif /* XNU_STUB_OSMETACLASS_H */
