// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tells macOS how hot the tablet is (s6 tune thermal.macos, 0 = macOS always hears "normal"), so that ProcessInfo.thermalState is right and programs
// can do less by themselves. Opd2515ThermalLevel.h says how that goes on a Mac and where we know it from. It is only a word: our own policy decides
// about the clocks, as before.
//
// Adapted from package/power/IcelandThermalLevel.cpp of the UniXNU port for the OnePlus Pad 3 Pro (zhangxucheng018/UniXNU-iceland, BSD-2-Clause-Patent).
// Different here: the level is that of our own thermal policy instead of a second set of temperatures, and it only follows what lasts.
//
// thermalmonitord looks for a service of the class AppleSMCSensorDispatcher, so ours has that name, and this file's constructors run late and only when
// macOS has not loaded a class of that name before. The service is there from the start of the drivers, before that program. It stays while the switch is
// off and says 0 then. The boot argument opd-mtpl=0 leaves it out.
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "Opd2515ThermalLevel.h"

namespace level = opd2515_thermal_level;

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void opd2515_thermal_mac_classes(void) __asm__("__GLOBAL__sub_I_Opd2515ThermalMac.cpp");
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
uint32_t opd2515_thermal_get_macos_level(void);
uint32_t opd2515_thermal_macos_test_ms(void);
uint8_t  opd2515_thermal_get_pressure(void);
}

static const char kRight[] = "com.apple.private.smcsensor.user-access";   // thermalmonitord has it, ordinary programs do not
static volatile uint32_t gOn = 0u, gOpens, gRefused, gReads, gWrites, gOdd; // default OFF per Hot-Toggle First
static const char *gState = "not published";

static uint32_t levelNow() { return __atomic_load_n(&gOn, __ATOMIC_ACQUIRE) != 0u ? opd2515_thermal_get_macos_level() : 0u; }
static void count(volatile uint32_t *n) { (void)__atomic_add_fetch(n, 1u, __ATOMIC_RELAXED); }

class AppleSMCSensorDispatcher : public IOService {
    OSDeclareDefaultStructors(AppleSMCSensorDispatcher)
};
OSDefineMetaClassAndStructors(AppleSMCSensorDispatcher, IOService)

class AppleSMCSensorDispatcherUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCSensorDispatcherUserClient)

    static IOReturn sCount(OSObject *, void *, IOExternalMethodArguments *a) {
        a->scalarOutput[0] = 1u;
        return kIOReturnSuccess;
    }
    static IOReturn give(IOExternalMethodArguments *a, uint32_t first) {
        if (!a->structureOutput) return kIOReturnBadArgument;
        uint32_t out[level::kSlots];
        level::list(out, first);
        memcpy(a->structureOutput, out, sizeof(out));
        return kIOReturnSuccess;
    }
    static IOReturn sKeys(OSObject *, void *, IOExternalMethodArguments *a) { return give(a, level::kKey); }
    static IOReturn sValues(OSObject *, void *, IOExternalMethodArguments *a) {
        count(&gReads);
        return give(a, levelNow());
    }
    // It wants to leave values of its own in the SMC. Nobody reads them here.
    static IOReturn sWrite(OSObject *, void *, IOExternalMethodArguments *a) {
        const bool ok = level::writeOk(static_cast<const uint8_t *>(a->structureInput), a->structureInputSize);
        count(ok ? &gWrites : &gOdd);
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
    }

public:
    bool initWithTask(task_t owner, void *token, UInt32 type) override {
        OSObject *right = copyClientEntitlement(owner, kRight);
        const bool may = right == kOSBooleanTrue;
        OSSafeReleaseNULL(right);
        if (!may) {
            count(&gRefused);
            return false;
        }
        if (!IOUserClient::initWithTask(owner, token, type)) return false;
        setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
        return true;
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(AppleSMCSensorDispatcher, provider) || !IOUserClient::start(provider)) return false;
        count(&gOpens);
        return true;
    }
    IOReturn clientClose(void) override {
        if (getProvider() != nullptr) terminate();
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) override {
        static const IOExternalMethodDispatch kMethods[level::kSelectors] = {
            {&AppleSMCSensorDispatcherUserClient::sCount, 0, 0, 1, 0},
            {&AppleSMCSensorDispatcherUserClient::sKeys, 0, 0, 0, level::kListBytes},
            {&AppleSMCSensorDispatcherUserClient::sValues, 0, 0, 0, level::kListBytes},
            {&AppleSMCSensorDispatcherUserClient::sWrite, 0, level::kWriteBytes, 0, 0},
        };
        if (selector >= level::kSelectors) {
            count(&gOdd);
            return kIOReturnUnsupported;
        }
        return IOUserClient::externalMethod(selector, a, const_cast<IOExternalMethodDispatch *>(&kMethods[selector]), this, nullptr);
    }
};
OSDefineMetaClassAndStructors(AppleSMCSensorDispatcherUserClient, IOUserClient)

static bool nameTaken(const char *name) {
    const OSSymbol *s = OSSymbol::withCString(name);
    const bool taken = !s || OSMetaClass::getMetaClassWithName(s) != nullptr;
    OSSafeReleaseNULL(s);
    return taken;
}

static const char *publish() {
    if (nameTaken("AppleSMCSensorDispatcher") || nameTaken("AppleSMCSensorDispatcherUserClient")) return "macOS has its own";
    IOService *const parent = IOService::getResourceService();
    void *load = parent ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
    if (!load) return "preModLoad";
    opd2515_thermal_mac_classes();
    if (OSMetaClass::postModLoad(load) != KERN_SUCCESS) return "postModLoad";
    AppleSMCSensorDispatcher *svc = OSTypeAlloc(AppleSMCSensorDispatcher);
    bool attached = false, ok = false;
    if (svc && svc->init() && (attached = svc->attach(parent)) && svc->start(parent)) {
        svc->setProperty("IOUserClientClass", "AppleSMCSensorDispatcherUserClient");
        svc->registerService();
        ok = true;
    } else if (attached) {
        svc->detach(parent);
    }
    OSSafeReleaseNULL(svc);
    return ok ? "published" : "start";
}

extern "C" {

void opd2515_thermal_mac_set(uint32_t on) { __atomic_store_n(&gOn, on != 0u ? 1u : 0u, __ATOMIC_RELEASE); }

// Once, from the start of the thermal driver.
void opd2515_thermal_mac_init(void) {
    uint32_t v = 0u;
    if (!PE_parse_boot_argn("opd-mtpl", &v, sizeof(v)) || v != 0u) gState = publish();
}

void opd2515_thermal_mac_print(void) {
    static constexpr const char *kName[] = {"nominal", "moderate", "heavy", "trapping"};
    const uint32_t l = levelNow();
    sm8845_usbcon_printf("\r\n[thermal] macOS: on=%u service=%s level=%u (%s), the policy says %u, test %u s | opened=%u refused=%u reads=%u writes=%u odd=%u\r\n",
                         gOn, gState, l, kName[l <= 3u ? l : 3u], opd2515_thermal_get_pressure(), (opd2515_thermal_macos_test_ms() + 999u) / 1000u, gOpens, gRefused, gReads, gWrites, gOdd);
}

}  // extern "C"
