/*
 * MiniIOReport (2026-12-06, the K40's): a stand-in for IOReportHub of Apple's IOReportFamily, the service libIOReport
 * reads the drivers' reports through. Boot-arg ioreport=1 (default 0: no such service, as before).
 *
 * from oosexgang/hakios-xnu-kernel common aae6e8b9: iokit: IOReportHub, so libIOReport can subscribe to reports
 * (their drivers/iokit/MiniIOReport.cpp, as it was; here: behind the boot-arg, a bound on the drivers of one
 * subscription, the driver list sized by the drivers named, and a line in the loader's log for the first calls).
 *
 * A driver says what it reports in its IOReportLegend property (IOReportLegend::addReporterLegend()), and
 * libIOReport finds the channels there, in the registry, without any help. Reading them takes this service:
 * IOReportCreateSubscription() opens IOReportHub, hands it the channels it wants, and maps the buffer it gets back;
 * IOReportCreateSamples() asks for that buffer to be filled again and reads it. Without the service every
 * subscription fails ("Could not open IOReportHub"): PowerlogCore and its operators, CoreBrightness, SpringBoard,
 * MultitouchSupport and analyticsd link libIOReport on 20F66 (read from its binaries).
 * Upstream's analyticsd died at its daily rollover without the hub; ours dies in strlen(NULL) every ~10 s from
 * launch, which this may or may not change -- the test is a census of "Could not open IOReportHub" lines and of analyticsd's crashes, with and without it.
 *
 * NOTE: no driver of this kernel publishes an IOReportLegend yet (upstream's display swap counters live in
 * MiniIOMobileFramebuffer.cpp, not taken here), so a subscription finds no channel of ours: what this changes is that
 * the hub opens and answers.
 *
 * The user client, as libIOReport 116 and the IOReportFamily of Darwin 27 have it. 20F66's libIOReport (1.0.0) calls
 * selectors 0, 2 and 3 and IOConnectMapMemory() with the token as the memory type; no call of selector 5 was found
 * in it (hxk-backport-1206.md 4.2):
 *   0  open                       nothing in or out
 *   1  close                      nothing in or out
 *   2  configure interests        in: { uint32 count; uint32 pad; { uint64 driver ID, channel ID, channel type }
 *                                 [count] }, the registry entry ID of each channel's driver; out: one scalar, the
 *                                 subscription's buffer, which is what IOConnectMapMemory() is then given as the
 *                                 memory type. The channels' drivers are each asked for their element count
 *                                 (kIOReportGetDimensions) and to start counting (kIOReportEnable).
 *   3  update                     in: the subscription. Each driver writes its channels' IOReportElements
 *                                 (updateReport(kIOReportCopyChannelData)), all of them into the buffer.
 *   5  update with deltas         in: the subscription and a snapshot tag (analyticsd's is "CoreAnal" on 27). The
 *                                 same, but the simple channels' values are written as the change since the last
 *                                 update with that tag (the whole value the first time; the newest value if one
 *                                 went backwards).
 * libIOReport finds each channel in the buffer by its driver and channel ID, so the order of the elements is free.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKernelReportStructs.h>
#include <IOKit/IOReportTypes.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);

/* (GenericARMPE.cpp's start() calls it; MiniDrivers.h is an upstream template here, so the prototype is our own) */
void MiniIOReportStart(void);

enum {
	kMiniReportOpen = 0,
	kMiniReportClose = 1,
	kMiniReportConfigureInterests = 2,
	kMiniReportUpdate = 3,
	kMiniReportUpdateWithDeltas = 5,
};

#define REPORT_SUBSCRIPTIONS    16              /* a client's subscriptions at once */
#define REPORT_SNAPSHOTS        8               /* a subscription's snapshot tags at once (deltas) */
#define REPORT_MAX_INTERESTS    (64 * 1024)     /* channels in one subscription */
#define REPORT_MAX_ELEMENTS     (256 * 1024)    /* elements in one subscription's buffer (16 MB) */
/*
 * (ours) drivers in one subscription: each costs a registry match and a list; a real subscription names a few. 64 Ki
 * distinct "drivers" were 2^31 comparisons and 64 Ki registry look-ups with the client's lock held.
 */
#define REPORT_MAX_DRIVERS      256
#define REPORT_LOG_LINES        48              /* (ours) the first calls of a boot said in the loader's log */

struct MiniReportInterest {
	uint64_t driverID;
	uint64_t channelID;
	uint64_t channelType;
};

/* the channels of one driver, as one IOReportChannelList, in the order they were asked for */
struct MiniReportDriver {
	IOService *           service;
	IOReportChannelList * list;
	size_t                listSize;
	int                   elements;
};

struct MiniReportSnapshot {
	uint64_t          tag;
	IOReportElement * last;                 /* the values written at the last update with this tag */
	uint32_t          count;
};

struct MiniReportSubscription {
	MiniReportDriver *         drivers;
	uint32_t                   driverCount;
	uint32_t                   elements;
	IOBufferMemoryDescriptor * shared;      /* the client's mapping: elements of 64 bytes */
	IOBufferMemoryDescriptor * staging;     /* where the drivers append theirs */
	MiniReportSnapshot         snapshots[REPORT_SNAPSHOTS];
	uint32_t                   nextSnapshot;
};

static uint32_t gReportLines;           /* lines said so far (REPORT_LOG_LINES) */

static bool
reportLine(void)
{
	if (gReportLines >= REPORT_LOG_LINES) {
		return false;           /* (looked at first: the count never wraps) */
	}
	return OSIncrementAtomic((volatile SInt32 *) &gReportLines) < REPORT_LOG_LINES;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOReportHub : public IOService
{
	OSDeclareDefaultStructors(IOReportHub);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOReportHub, IOService);

bool
IOReportHub::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "IOReportUserClient");
	setName("IOReportHub");
	registerService();
	return true;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOReportUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOReportUserClient);

	IOLock *                 fLock;
	MiniReportSubscription * fSubscriptions[REPORT_SUBSCRIPTIONS];

	IOReturn configure(const void * bytes, size_t size, uint64_t * token);
	IOReturn update(uint64_t token, uint64_t tag);
	void     drop(MiniReportSubscription * subscription);
	MiniReportSubscription * find(uint64_t token);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options,
	    IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOReportUserClient, IOUserClient);

bool
IOReportUserClient::start(IOService * provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	return fLock != NULL;
}

void
IOReportUserClient::free(void)
{
	if (fLock != NULL) {
		for (unsigned i = 0; i < REPORT_SUBSCRIPTIONS; i++) {
			if (fSubscriptions[i] != NULL) {
				drop(fSubscriptions[i]);
				fSubscriptions[i] = NULL;
			}
		}
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOReportUserClient::clientClose(void)
{
	IOLockLock(fLock);
	for (unsigned i = 0; i < REPORT_SUBSCRIPTIONS; i++) {
		if (fSubscriptions[i] != NULL) {
			drop(fSubscriptions[i]);
			fSubscriptions[i] = NULL;
		}
	}
	IOLockUnlock(fLock);
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* the drivers stop counting what nobody reads any more */
void
IOReportUserClient::drop(MiniReportSubscription * subscription)
{
	for (uint32_t i = 0; subscription->drivers != NULL && i < subscription->driverCount; i++) {
		MiniReportDriver * driver = &subscription->drivers[i];

		if (driver->service != NULL) {
			int channels = 0;

			if (driver->list != NULL) {
				(void) driver->service->configureReport(driver->list, kIOReportDisable, &channels, NULL);
			}
			driver->service->release();
		}
		if (driver->list != NULL) {
			IOFree(driver->list, driver->listSize);
		}
	}
	if (subscription->drivers != NULL) {
		IOFree(subscription->drivers, sizeof(MiniReportDriver) * subscription->driverCount);
	}
	for (unsigned i = 0; i < REPORT_SNAPSHOTS; i++) {
		if (subscription->snapshots[i].last != NULL) {
			IOFree(subscription->snapshots[i].last, sizeof(IOReportElement) * subscription->snapshots[i].count);
		}
	}
	OSSafeReleaseNULL(subscription->shared);
	OSSafeReleaseNULL(subscription->staging);
	IOFree(subscription, sizeof(*subscription));
}

MiniReportSubscription *
IOReportUserClient::find(uint64_t token)
{
	return token >= 1 && token <= REPORT_SUBSCRIPTIONS ? fSubscriptions[token - 1] : NULL;
}

IOReturn
IOReportUserClient::configure(const void * bytes, size_t size, uint64_t * token)
{
	const MiniReportInterest * interests = (const MiniReportInterest *) ((const uint8_t *) bytes + 8);
	uint32_t count, slot, total = 0, drivers = 0;
	MiniReportSubscription * subscription;
	uint64_t * ids;
	uint32_t * channels;

	if (size < 8) {
		return kIOReturnBadArgument;
	}
	count = *(const uint32_t *) bytes;
	if (count == 0 || count > REPORT_MAX_INTERESTS || size < 8 + (size_t) count * sizeof(MiniReportInterest)) {
		return kIOReturnBadArgument;
	}
	for (slot = 0; slot < REPORT_SUBSCRIPTIONS && fSubscriptions[slot] != NULL; slot++) {
	}
	if (slot == REPORT_SUBSCRIPTIONS) {
		return kIOReturnNoResources;
	}
	/* the drivers, each once, in the order they first come (ours: at most REPORT_MAX_DRIVERS of them) */
	ids = (uint64_t *) IOMallocZero(sizeof(uint64_t) * REPORT_MAX_DRIVERS);
	channels = (uint32_t *) IOMallocZero(sizeof(uint32_t) * REPORT_MAX_DRIVERS);
	if (ids == NULL || channels == NULL) {
		if (ids != NULL) {
			IOFree(ids, sizeof(uint64_t) * REPORT_MAX_DRIVERS);
		}
		if (channels != NULL) {
			IOFree(channels, sizeof(uint32_t) * REPORT_MAX_DRIVERS);
		}
		return kIOReturnNoMemory;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t d;

		for (d = 0; d < drivers && ids[d] != interests[i].driverID; d++) {
		}
		if (d == drivers) {
			if (drivers == REPORT_MAX_DRIVERS) {
				IOFree(ids, sizeof(uint64_t) * REPORT_MAX_DRIVERS);
				IOFree(channels, sizeof(uint32_t) * REPORT_MAX_DRIVERS);
				return kIOReturnBadArgument;
			}
			ids[drivers++] = interests[i].driverID;
		}
		channels[d]++;
	}
	subscription = (MiniReportSubscription *) IOMallocZero(sizeof(*subscription));
	if (subscription != NULL) {
		subscription->drivers = (MiniReportDriver *) IOMallocZero(sizeof(MiniReportDriver) * drivers);
		subscription->driverCount = subscription->drivers != NULL ? drivers : 0;
	}
	if (subscription == NULL || subscription->drivers == NULL) {
		if (subscription != NULL) {
			drop(subscription);
		}
		IOFree(ids, sizeof(uint64_t) * REPORT_MAX_DRIVERS);
		IOFree(channels, sizeof(uint32_t) * REPORT_MAX_DRIVERS);
		return kIOReturnNoMemory;
	}
	for (uint32_t d = 0; d < drivers; d++) {
		MiniReportDriver * driver = &subscription->drivers[d];
		OSDictionary * matching = IOService::registryEntryIDMatching(ids[d]);

		driver->listSize = sizeof(IOReportChannelList) + sizeof(IOReportChannel) * channels[d];
		driver->list = (IOReportChannelList *) IOMallocZero(driver->listSize);
		if (driver->list == NULL) {
			OSSafeReleaseNULL(matching);
			continue;
		}
		for (uint32_t i = 0; i < count; i++) {
			if (interests[i].driverID == ids[d]) {
				IOReportChannel * channel = &driver->list->channels[driver->list->nchannels++];

				channel->channel_id = interests[i].channelID;
				memcpy(&channel->channel_type, &interests[i].channelType, sizeof(channel->channel_type));
			}
		}
		driver->service = matching != NULL ? IOService::copyMatchingService(matching) : NULL;
		OSSafeReleaseNULL(matching);
		if (driver->service == NULL) {
			continue;               /* gone since the legend was read: its channels are just not in the buffer */
		}
		int elements = 0, enabled = 0;
		IOReturn ret = driver->service->configureReport(driver->list, kIOReportGetDimensions, &elements, NULL);

		if (ret != kIOReturnSuccess || elements < 0 || total + (uint32_t) elements > REPORT_MAX_ELEMENTS) {
			hakios_tl("MiniIOReport: %s gives %d elements for %u channels (%#x): left out\n",
			    driver->service->getName(), elements, driver->list->nchannels, ret);
			driver->service->release();
			driver->service = NULL;
			continue;
		}
		(void) driver->service->configureReport(driver->list, kIOReportEnable, &enabled, NULL);
		driver->elements = elements;
		total += (uint32_t) elements;
	}
	IOFree(ids, sizeof(uint64_t) * REPORT_MAX_DRIVERS);
	IOFree(channels, sizeof(uint32_t) * REPORT_MAX_DRIVERS);
	if (total == 0) {
		drop(subscription);
		if (reportLine()) {
			char name[32];

			proc_selfname(name, sizeof(name));
			hakios_tl("MiniIOReport: %s asked for %u channels of %u drivers: none gives an element, refused as "
			    "Apple's (a zero-element buffer)\n", name, count, drivers);
		}
		return kIOReturnBadArgument;    /* (Apple's: "channel selection => zero-element buffer") */
	}
	subscription->elements = total;
	subscription->shared = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, sizeof(IOReportElement) * total, page_size);
	subscription->staging = IOBufferMemoryDescriptor::withCapacity(sizeof(IOReportElement) * total, kIODirectionInOut);
	if (subscription->shared == NULL || subscription->staging == NULL) {
		drop(subscription);
		return kIOReturnNoMemory;
	}
	bzero(subscription->shared->getBytesNoCopy(), sizeof(IOReportElement) * total);
	fSubscriptions[slot] = subscription;
	*token = slot + 1;
	if (reportLine()) {
		char name[32];

		proc_selfname(name, sizeof(name));
		hakios_tl("MiniIOReport: %s subscribes to %u channels of %u drivers: %u elements (token %u)\n", name, count,
		    drivers, total, slot + 1);
	}
	return kIOReturnSuccess;
}

IOReturn
IOReportUserClient::update(uint64_t token, uint64_t tag)
{
	MiniReportSubscription * subscription = find(token);

	if (subscription == NULL) {
		return kIOReturnBadArgument;
	}
	subscription->staging->setLength(0);
	for (uint32_t d = 0; d < subscription->driverCount; d++) {
		MiniReportDriver * driver = &subscription->drivers[d];
		int added = 0;

		if (driver->service == NULL || driver->list == NULL) {
			continue;
		}
		(void) driver->service->updateReport(driver->list, kIOReportCopyChannelData, &added, subscription->staging);
	}

	IOReportElement * out = (IOReportElement *) subscription->shared->getBytesNoCopy();
	const IOReportElement * in = (const IOReportElement *) subscription->staging->getBytesNoCopy();
	uint32_t got = (uint32_t) (subscription->staging->getLength() / sizeof(IOReportElement));

	if (got > subscription->elements) {
		got = subscription->elements;
	}
	memcpy(out, in, sizeof(IOReportElement) * got);
	/* the rest empty: no channel's elements, which libIOReport steps over one by one */
	bzero(out + got, sizeof(IOReportElement) * (subscription->elements - got));
	if (tag == 0) {
		return kIOReturnSuccess;
	}

	MiniReportSnapshot * snapshot = NULL;
	for (unsigned i = 0; i < REPORT_SNAPSHOTS; i++) {
		if (subscription->snapshots[i].last != NULL && subscription->snapshots[i].tag == tag) {
			snapshot = &subscription->snapshots[i];
		}
	}
	if (snapshot == NULL) {
		snapshot = &subscription->snapshots[subscription->nextSnapshot++ % REPORT_SNAPSHOTS];
		if (snapshot->last != NULL) {
			IOFree(snapshot->last, sizeof(IOReportElement) * snapshot->count);
			snapshot->last = NULL;
		}
		snapshot->tag = tag;
		snapshot->count = 0;
	}
	for (uint32_t i = 0; i < got; i++) {
		const IOReportElement * before = NULL;
		int values;

		switch (in[i].channel_type.report_format) {
		case kIOReportFormatSimple:
			values = 1;
			break;
		case kIOReportFormatSimpleArray:
			values = IOR_VALUES_PER_ELEMENT;
			break;
		default:
			values = 0;             /* states and histograms as they are */
			break;
		}
		/* the same channel's element at the last update: usually at the same place */
		if (values != 0 && snapshot->last != NULL) {
			for (uint32_t j = 0; j < snapshot->count; j++) {
				uint32_t k = (i + j) % snapshot->count;

				if (snapshot->last[k].provider_id == in[i].provider_id &&
				    snapshot->last[k].channel_id == in[i].channel_id &&
				    snapshot->last[k].channel_type.element_idx == in[i].channel_type.element_idx) {
					before = &snapshot->last[k];
					break;
				}
			}
		}
		for (int v = 0; before != NULL && v < values; v++) {
			/* (8796's IOReportElementValues are unsigned; the simple values in them are signed) */
			int64_t now = (int64_t) in[i].values.v[v], then = (int64_t) before->values.v[v];

			out[i].values.v[v] = (uint64_t) (now >= then ? now - then : now);
		}
	}
	if (snapshot->count != got) {
		if (snapshot->last != NULL) {
			IOFree(snapshot->last, sizeof(IOReportElement) * snapshot->count);
		}
		snapshot->last = (IOReportElement *) IOMalloc(sizeof(IOReportElement) * got);
		snapshot->count = snapshot->last != NULL ? got : 0;
	}
	if (snapshot->last != NULL) {
		memcpy(snapshot->last, in, sizeof(IOReportElement) * got);
	}
	return kIOReturnSuccess;
}

IOReturn
IOReportUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	IOReturn ret = kIOReturnUnsupported;

	switch (selector) {
	case kMiniReportOpen:
		if (reportLine()) {
			char name[32];

			proc_selfname(name, sizeof(name));
			hakios_tl("MiniIOReport: %s opens IOReportHub\n", name);
		}
		return kIOReturnSuccess;

	case kMiniReportClose:
		return kIOReturnSuccess;

	case kMiniReportConfigureInterests: {
		void * bytes = (void *) args->structureInput;
		size_t size = args->structureInputSize;
		void * copied = NULL;
		uint64_t token = 0;

		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		/* (past 4 KB the input comes as a descriptor) */
		if (bytes == NULL && args->structureInputDescriptor != NULL) {
			size = (size_t) args->structureInputDescriptor->getLength();
			if (size < 8 || size > 8 + sizeof(MiniReportInterest) * REPORT_MAX_INTERESTS) {
				return kIOReturnBadArgument;
			}
			copied = IOMalloc(size);
			if (copied == NULL) {
				return kIOReturnNoMemory;
			}
			if (args->structureInputDescriptor->readBytes(0, copied, size) != size) {
				IOFree(copied, size);
				return kIOReturnBadArgument;
			}
			bytes = copied;
		}
		if (bytes == NULL) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		ret = configure(bytes, size, &token);
		IOLockUnlock(fLock);
		if (copied != NULL) {
			IOFree(copied, size);
		}
		args->scalarOutput[0] = token;
		args->scalarOutputCount = 1;
		return ret;
	}

	case kMiniReportUpdate:
		if (args->scalarInputCount < 1) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		ret = update(args->scalarInput[0], 0);
		IOLockUnlock(fLock);
		return ret;

	case kMiniReportUpdateWithDeltas:
		if (args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		ret = update(args->scalarInput[0], args->scalarInput[1]);
		IOLockUnlock(fLock);
		return ret;
	}
	if (reportLine()) {
		char name[32];

		proc_selfname(name, sizeof(name));
		hakios_tl("MiniIOReport: %s calls selector %u: not known here\n", name, selector);
	}
	return ret;
}

/* the memory type is the subscription's number, as configure interests gave it */
IOReturn
IOReportUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	MiniReportSubscription * subscription;

	IOLockLock(fLock);
	subscription = find(type);
	if (subscription == NULL) {
		IOLockUnlock(fLock);
		return kIOReturnBadArgument;
	}
	subscription->shared->retain();
	*memory = subscription->shared;
	*options = kIOMapReadOnly;
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

void
MiniIOReportStart(void)
{
	uint32_t on = 0;

	PE_parse_boot_argn("ioreport", &on, sizeof(on));
	if (!on) {
		return;                 /* (as before: no IOReportHub, libIOReport says "Could not open IOReportHub") */
	}
	/* where the real one is: IOService:/IOResources/IOReportHub */
	IOService * resources = IOService::getResourceService();
	IOReportHub * hub = OSTypeAlloc(IOReportHub);

	if (resources == NULL || hub == NULL || !hub->init() || !hub->attach(resources)) {
		OSSafeReleaseNULL(hub);
		hakios_tl("MiniIOReport: cannot create the service\n");
		return;
	}
	if (!hub->start(resources)) {
		hub->detach(resources);
		hakios_tl("MiniIOReport: the service did not start\n");
	} else {
		hakios_tl("MiniIOReport: IOReportHub published under IOResources (ioreport=1)\n");
	}
	hub->release();
}
