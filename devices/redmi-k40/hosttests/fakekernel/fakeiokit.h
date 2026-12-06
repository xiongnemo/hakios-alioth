/*
 * Just enough of IOKit and libkern's C++ for iokit/Kernel/hakios.battery.cpp to compile as it is and run as a host
 * program: reference-counted objects, numbers, symbols, booleans, dictionaries, and an IOPMPowerSource whose setters and
 * properties land in one table the test reads (fake_property()). Nothing is registered anywhere; updateStatus() is counted.
 * The IOKit/... and libkern/c++/... stand-in headers (made by run.sh) include this file.
 */
#ifndef FAKEIOKIT_H
#define FAKEIOKIT_H

#include "fakekernel.h"

class OSObject {
public:
	OSObject() : refs(1) {}
	virtual ~OSObject() {}
	void retain() const { refs++; }
	void release() const { if (--refs == 0) delete this; }
	int retainCount() const { return refs; }
private:
	mutable int refs;
};

class OSNumber : public OSObject {
public:
	static OSNumber *withNumber(unsigned long long value, unsigned int bits)
	{
		OSNumber *n = new OSNumber;
		n->value = bits >= 64 ? value : value & ((1ull << bits) - 1);
		return n;
	}
	unsigned long long unsigned64BitValue() const { return value; }
	unsigned int unsigned32BitValue() const { return (unsigned int)value; }
private:
	unsigned long long value;
};

class OSBoolean : public OSObject {
public:
	explicit OSBoolean(bool v) : value(v) {}
	bool isTrue() const { return value; }
private:
	bool value;
};
extern OSBoolean *const kOSBooleanTrue;
extern OSBoolean *const kOSBooleanFalse;

class OSSymbol : public OSObject {
public:
	static const OSSymbol *withCString(const char *text)
	{
		OSSymbol *s = new OSSymbol;
		snprintf(s->text, sizeof(s->text), "%s", text);
		return s;
	}
	const char *getCStringNoCopy() const { return text; }
private:
	char text[96];
};

/* a table of keys and objects (what a dictionary and a registry entry's properties both are here) */
class FakeTable {
public:
	FakeTable() : count(0) {}
	~FakeTable() { for (unsigned i = 0; i < count; i++) entries[i].object->release(); }
	void set(const char *key, OSObject *object)
	{
		if (object == NULL) return;
		object->retain();
		for (unsigned i = 0; i < count; i++) {
			if (strcmp(entries[i].key, key) == 0) {
				entries[i].object->release();
				entries[i].object = object;
				return;
			}
		}
		if (count < 64) {
			snprintf(entries[count].key, sizeof(entries[count].key), "%s", key);
			entries[count++].object = object;
		} else {
			object->release();
		}
	}
	void remove(const char *key)
	{
		for (unsigned i = 0; i < count; i++) {
			if (strcmp(entries[i].key, key) == 0) {
				entries[i].object->release();
				entries[i] = entries[--count];
				return;
			}
		}
	}
	OSObject *get(const char *key) const
	{
		for (unsigned i = 0; i < count; i++) {
			if (strcmp(entries[i].key, key) == 0) return entries[i].object;
		}
		return NULL;
	}
private:
	struct { char key[96]; OSObject *object; } entries[64];
	unsigned count;
};

class OSDictionary : public OSObject {
public:
	static OSDictionary *withCapacity(unsigned int capacity) { (void)capacity; return new OSDictionary; }
	bool setObject(const char *key, OSObject *object) { table.set(key, object); return true; }
	bool setObject(const OSSymbol *key, OSObject *object) { table.set(key->getCStringNoCopy(), object); return true; }
	OSObject *getObject(const char *key) const { return table.get(key); }
private:
	FakeTable table;
};

class IOService : public OSObject {
public:
	virtual bool init(OSDictionary *dictionary = NULL) { (void)dictionary; return true; }
	virtual bool attach(IOService *provider) { (void)provider; return true; }
	virtual void detach(IOService *provider) { (void)provider; }
	virtual bool start(IOService *provider) { (void)provider; return true; }
	virtual void setName(const char *name) { (void)name; }
	virtual void registerService(unsigned int options = 0) { (void)options; }
	bool setProperty(const char *key, OSObject *object) { properties.set(key, object); return true; }
	bool setProperty(const OSSymbol *key, OSObject *object) { properties.set(key->getCStringNoCopy(), object); return true; }
	void removeProperty(const char *key) { properties.remove(key); }
	OSObject *getProperty(const char *key) const { return properties.get(key); }
	static IOService *getPlatform();
private:
	FakeTable properties;
};

/* IOPMPowerSource's setters, each into the properties under Apple's key */
class IOPMPowerSource : public IOService {
public:
	void setPSProperty(const OSSymbol *key, OSObject *object) { setProperty(key, object); }
	void setBatteryInstalled(bool v) { flag("BatteryInstalled", v); }
	void setExternalConnected(bool v) { flag("ExternalConnected", v); }
	void setExternalChargeCapable(bool v) { flag("ExternalChargeCapable", v); }
	void setIsCharging(bool v) { flag("IsCharging", v); }
	void setCurrentCapacity(unsigned int v) { number("CurrentCapacity", v); }
	void setMaxCapacity(unsigned int v) { number("MaxCapacity", v); }
	void setVoltage(unsigned int v) { number("Voltage", v); }
	void setAmperage(int v) { number("Amperage", (unsigned long long)(long long)v); }
	void setCycleCount(unsigned int v) { number("CycleCount", v); }
	virtual void updateStatus(void) { updates++; }
	unsigned updates = 0;
private:
	void flag(const char *key, bool v) { setProperty(key, v ? kOSBooleanTrue : kOSBooleanFalse); }
	void number(const char *key, unsigned long long v) { OSNumber *n = OSNumber::withNumber(v, 32); setProperty(key, n); n->release(); }
};

#define OSDeclareDefaultStructors(className)
#define OSDefineMetaClassAndStructors(className, superName)
#define OSTypeAlloc(type)       (new type)
#define OSSafeReleaseNULL(p)    do { if ((p) != NULL) { (p)->release(); (p) = NULL; } } while (0)
#define APPLE_KEXT_OVERRIDE     override

#define kIOPMPSAdapterDetailsKey                "AdapterDetails"
#define kIOPMPSAdapterDetailsWattsKey           "Watts"
#define kIOPMPSAdapterDetailsAmperageKey        "Current"
#define kIOPMPSAdapterDetailsVoltage            "AdapterVoltage"
#define kIOPMPSAdapterDetailsFamilyKey          "FamilyCode"

#endif /* FAKEIOKIT_H */
