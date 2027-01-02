#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Syntax-compilation and contract checks for Opd2515DuoBarService.cpp and Duo bar DPU ordering."""

from __future__ import annotations

import pathlib
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
PACKAGE = ROOT / "board/opd2515/package"
SERVICE_CPP = PACKAGE / "Opd2515DuoBarService.cpp"
DPU_CPP = PACKAGE / "Opd2515DpuProbe.cpp"

STUB_HEADERS: dict[str, str] = {
    "IOKit/IOLib.h": r"""
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

#ifndef __printflike
#define __printflike(fmtarg, firstvararg) __attribute__((format(printf, fmtarg, firstvararg)))
#endif

typedef int IOReturn;
typedef uint32_t UInt32;
typedef uint32_t IOOptionBits;
typedef uint64_t IOByteCount;
typedef uint64_t addr64_t;
typedef uint64_t io_user_reference_t;

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNoMemory = -1;
constexpr IOReturn kIOReturnBadArgument = -2;
constexpr IOReturn kIOReturnUnsupported = -3;
constexpr IOReturn kIOReturnNotPermitted = -4;
constexpr IOReturn kIOReturnBusy = -5;
constexpr IOReturn kIOReturnNotReady = -6;
constexpr IOReturn kIOReturnNotAttached = -7;

constexpr IOOptionBits kIODirectionInOut = 0x3u;
constexpr IOOptionBits kIOMemoryKernelUserShared = 0x100u;
constexpr IOOptionBits kIOMemoryMapperNone = 0x800u;
constexpr IOOptionBits kIOMapReadOnly = 0x2000u;

constexpr size_t page_size = 4096u;

void *IOMallocData(size_t size);
void IOFreeData(void *address, size_t size);
void IOSleep(unsigned milliseconds);
""",
    "IOKit/IOLocks.h": r"""
#pragma once
struct IOLock;
IOLock *IOLockAlloc(void);
void IOLockFree(IOLock *lock);
void IOLockLock(IOLock *lock);
void IOLockUnlock(IOLock *lock);
""",
    "IOKit/IOKitKeys.h": r"""
#pragma once
constexpr const char *kIOUserClientDefaultLockingKey = "IOUserClientDefaultLocking";
constexpr const char *kIOUserClientDefaultLockingSetPropertiesKey = "IOUserClientDefaultLockingSetProperties";
constexpr const char *kIOUserClientDefaultLockingSingleThreadExternalMethodKey =
    "IOUserClientDefaultLockingSingleThreadExternalMethod";
""",
    "libkern/c++/OSMetaClass.h": r"""
#pragma once
#include <stddef.h>
#include <stdint.h>

class OSObject {
public:
    virtual ~OSObject() = default;
    virtual void retain() const;
    virtual void release() const;
    virtual void free();
};

class OSMetaClass {
public:
    static void *preModLoad(const char *kmodName);
    static int postModLoad(void *loadHandle);
};

#define OSDeclareDefaultStructors(className) \
public: \
    className() = default; \
    ~className() override = default;

#define OSDefineMetaClassAndStructors(className, superClassName)

#define OSDynamicCast(type, object) (dynamic_cast<type *>(object))
#define OSSafeReleaseNULL(inst) do { if (inst) { (inst)->release(); (inst) = nullptr; } } while (0)
""",
    "libkern/c++/OSBoolean.h": r"""
#pragma once
#include <libkern/c++/OSMetaClass.h>
class OSBoolean : public OSObject {};
extern OSBoolean *kOSBooleanTrue;
""",
    "libkern/c++/OSNumber.h": r"""
#pragma once
#include <libkern/c++/OSMetaClass.h>
class OSNumber : public OSObject {};
""",
    "mach/mach_types.h": r"""
#pragma once
#include <stdint.h>
typedef struct task *task_t;
typedef struct thread *thread_t;
typedef uint32_t mach_port_t;
typedef int kern_return_t;
typedef int wait_result_t;
extern task_t kernel_task;
constexpr mach_port_t MACH_PORT_NULL = 0u;
constexpr kern_return_t KERN_SUCCESS = 0;
""",
    "mach/message.h": r"""
#pragma once
#include <mach/mach_types.h>
typedef uint32_t mach_msg_bits_t;
typedef uint32_t mach_msg_size_t;
typedef int32_t mach_msg_id_t;
struct mach_msg_header_t {
    mach_msg_bits_t msgh_bits;
    mach_msg_size_t msgh_size;
    mach_port_t msgh_remote_port;
    mach_port_t msgh_local_port;
    mach_port_t msgh_voucher_port;
    mach_msg_id_t msgh_id;
};
constexpr uint32_t MACH_MSG_TYPE_COPY_SEND = 19u;
constexpr uint32_t MACH64_SEND_TIMEOUT = 0x10u;
constexpr uint32_t MACH_MSG_TIMEOUT_NONE = 0u;
constexpr mach_msg_bits_t MACH_MSGH_BITS(uint32_t remote, uint32_t local) { return remote | (local << 8); }
kern_return_t mach_msg_send_from_kernel_with_options(mach_msg_header_t *msg, mach_msg_size_t send_size,
                                                     uint32_t option, uint32_t timeout_val);
""",
    "mach/kmod.h": r"""
#pragma once
struct kmod_info_t {
    const char *name;
};
""",
    "kern/ipc_mig.h": r"""
#pragma once
""",
    "kern/thread.h": r"""
#pragma once
#include <mach/mach_types.h>
typedef void (*thread_continue_t)(void *param, wait_result_t wait_result);
kern_return_t kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *new_thread);
void thread_deallocate(thread_t thread);
thread_t current_thread(void);
void thread_set_thread_name(thread_t th, const char *name);
""",
    "IOKit/IOBufferMemoryDescriptor.h": r"""
#pragma once
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/mach_types.h>

class IOMemoryDescriptor : public OSObject {
public:
    virtual IOReturn prepare(IOOptionBits forDirection = 0);
    virtual IOReturn complete(IOOptionBits forDirection = 0);
    virtual addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits options = 0);
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t inTask, IOOptionBits options,
                                                       size_t capacity, size_t alignment);
    virtual void *getBytesNoCopy();
};
""",
    "IOKit/IOService.h": r"""
#pragma once
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>

class OSDictionary;

class IOService : public OSObject {
public:
    virtual bool init(OSDictionary *dictionary = nullptr);
    virtual bool attach(IOService *provider);
    virtual void detach(IOService *provider);
    virtual bool start(IOService *provider);
    virtual void stop(IOService *provider);
    virtual void setName(const char *name);
    virtual bool setProperty(const char *key, const char *string);
    virtual bool setProperty(const char *key, unsigned long long value, unsigned int numberOfBits);
    virtual bool setProperty(const char *key, OSObject *object);
    virtual void registerService(IOOptionBits options = 0);
    virtual bool isInactive() const;
    virtual bool terminate(IOOptionBits options = 0);
    static IOService *getResourceService();
};
""",
    "IOKit/IOUserClient.h": r"""
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <mach/mach_types.h>

struct IOExternalMethodArguments {
    uint32_t selector;
    const uint64_t *scalarInput;
    uint32_t scalarInputCount;
    uint64_t *scalarOutput;
    uint32_t scalarOutputCount;
};

struct IOExternalMethodDispatch {};

class IOUserClient : public IOService {
public:
    virtual bool initWithTask(task_t owningTask, void *securityToken, UInt32 type);
    virtual IOReturn clientClose();
    virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference);
    virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory);
    virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon);
    static void releaseNotificationPort(mach_port_t port);
    static OSObject *copyClientEntitlement(task_t task, const char *entitlement);
};
""",
}


def strip_comments(text: str) -> str:
    token = r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|//[^\n]*|/\*.*?\*/'
    return re.sub(token, lambda m: m.group(0) if m.group(0)[0] in "\"'" else " ", text, flags=re.S)


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    depth = 0
    for i in range(source.index("{", start), len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[start : i + 1]
    raise AssertionError(f"unbalanced braces after {signature}")


class DuoBarServiceTests(unittest.TestCase):
    def test_service_cpp_syntax_compiles_cleanly(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if cxx is None:
            self.skipTest("no C++ compiler")
        with tempfile.TemporaryDirectory() as folder:
            stub_root = pathlib.Path(folder)
            for rel, content in STUB_HEADERS.items():
                hdr = stub_root / rel
                hdr.parent.mkdir(parents=True, exist_ok=True)
                hdr.write_text(content, encoding="utf-8")
            cmd = [
                cxx,
                "-std=c++17",
                "-fsyntax-only",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(stub_root),
                "-I",
                str(PACKAGE),
                str(SERVICE_CPP),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_single_cancel_touch_definition(self) -> None:
        src = strip_comments(SERVICE_CPP.read_text(encoding="utf-8"))
        defs = re.findall(r"\bvoid\s+opd2515_duobar_cancel_touch\s*\(\s*void\s*\)\s*\{", src)
        self.assertEqual(len(defs), 1, f"expected exactly 1 definition of opd2515_duobar_cancel_touch, got {len(defs)}")

    def test_duo_hw_active_hide_gen_release_acquire_contract(self) -> None:
        dpu = strip_comments(DPU_CPP.read_text(encoding="utf-8"))
        svc = strip_comments(SERVICE_CPP.read_text(encoding="utf-8"))

        # Writer publishes hwActive=true with release semantics after any hideGen increment.
        apply_body = function_body(dpu, "static bool duoApplyOverlayLocked(uint32_t bufIdx) {")
        self.assertRegex(
            apply_body,
            r"__atomic_store_n\s*\(\s*&gDuo\.hwActive\s*,\s*true\s*,\s*__ATOMIC_(?:RELEASE|SEQ_CST)\s*\)",
            "duoApplyOverlayLocked must publish gDuo.hwActive=true with release ordering",
        )
        self.assertNotRegex(
            dpu,
            r"__atomic_(?:load|store|exchange|fetch_add)_n?\s*\(\s*&gDuo\.(?:hwActive|hideGen)\b[^;]*__ATOMIC_RELAXED",
            "gDuo.hwActive and gDuo.hideGen must not use __ATOMIC_RELAXED",
        )

        # Readers acquire hwActive before loading hideGen so visible=true always observes the incremented hideGen.
        active_body = function_body(dpu, "bool opd2515_dpu_duo_active(void) {")
        self.assertRegex(
            active_body,
            r"__atomic_load_n\s*\(\s*&gDuo\.hwActive\s*,\s*__ATOMIC_(?:ACQUIRE|SEQ_CST)\s*\)",
            "opd2515_dpu_duo_active must load gDuo.hwActive with acquire ordering",
        )
        hide_gen_body = function_body(dpu, "uint32_t opd2515_dpu_duo_hide_gen(void) {")
        self.assertRegex(
            hide_gen_body,
            r"__atomic_load_n\s*\(\s*&gDuo\.hideGen\s*,\s*__ATOMIC_(?:ACQUIRE|SEQ_CST)\s*\)",
            "opd2515_dpu_duo_hide_gen must load gDuo.hideGen with acquire ordering",
        )

        push_body = function_body(svc, "void Opd2515DuoBarService::pushTouch(")
        active_pos = push_body.index("opd2515_dpu_duo_active()")
        hide_gen_pos = push_body.index("opd2515_dpu_duo_hide_gen()")
        self.assertLess(
            active_pos,
            hide_gen_pos,
            "pushTouch must acquire-load opd2515_dpu_duo_active() before reading opd2515_dpu_duo_hide_gen()",
        )


if __name__ == "__main__":
    unittest.main()
