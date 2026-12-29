// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Opd2515CdspRpc.h"
#include "qcom/QcomGlink.h"

// Only rproc calls publish/pump/receive. Callers on other threads only signal it.
void opd_npu_publish(const opd2515_cdsp::Caps &caps);
void opd_npu_pump(QcomGlink &link, QcomGlinkChannel *channel, bool connected);
bool opd_npu_receive(const uint8_t *data, uint32_t len);
void opd_npu_wake();
void opd_npu_irq(uint64_t when);
bool opd_npu_request_start();
void opd_npu_start_finished(bool failed);
void opd_npu_status();
bool opd_npu_accepting();
uint32_t opd_npu_epoch();
bool opd_npu_command_current(uint32_t queued);
bool opd_npu_checking(uint32_t ticket);
void opd_npu_checked(uint32_t ticket, bool up);
void opd_npu_check_link(uint32_t ticket);
uint32_t opd_npu_wait_proxy();
