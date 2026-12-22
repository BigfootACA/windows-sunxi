/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
#include "pwm_power_policy.h"

#define READY (SUNXI_PEP_PWM2_STATUS_ALLOW_ENROLL | SUNXI_PEP_PWM2_STATUS_BACKEND_READY | SUNXI_PEP_PWM2_STATUS_IN_D0)
#define R5_FLAGS (SUNXI_PEP_PWM2_STATUS_ALLOW_ENROLL | SUNXI_PEP_PWM2_STATUS_ALLOW_F1 | SUNXI_PEP_PWM2_STATUS_DEVICE_STARTED | SUNXI_PEP_PWM2_STATUS_BACKEND_READY)
#define RUNNING (READY | SUNXI_PEP_PWM2_STATUS_ENROLLED | SUNXI_PEP_PWM2_STATUS_DEVICE_STARTED | SUNXI_PEP_PWM2_STATUS_ALLOW_F1)

typedef struct { int d0, enrolled, f1, wdfHold, componentHold, fault; } MODEL;
static PWM_POLICY_DECISION step(MODEL *m, uint32_t flags, uint64_t mask, int allOff)
{
    int initialProof = PwmPolicyInitialD0Proof(flags, mask, 1, 1, m->d0, 1,
        m->wdfHold, m->componentHold, m->fault);
    PWM_POLICY_DECISION d = PwmPolicyEvaluate(flags, mask, m->d0,
        initialProof, allOff, m->fault);
    switch (d) {
    case PwmPolicyQuarantine: m->fault = 1; m->f1 = 0; break;
    case PwmPolicyDisabled: m->f1 = 0; break;
    case PwmPolicyWait: m->f1 = 0; break;
    case PwmPolicyBusy: m->f1 = 0; break;
    case PwmPolicyEnroll: m->enrolled = 1; m->wdfHold = 1; m->componentHold = 1; m->f1 = 0; break;
    case PwmPolicyHoldF0: m->enrolled = 1; m->wdfHold = 1; m->componentHold = 1; m->f1 = 0; break;
    case PwmPolicyReleaseF1: m->enrolled = 1; m->f1 = 1; m->wdfHold = 0; m->componentHold = 0; break;
    }
    return d;
}
int main(void)
{
    MODEL m = {.d0=1,.wdfHold=1,.componentHold=1};
    assert(R5_FLAGS == 0x27u);
    assert(step(&m, R5_FLAGS, 0, 1) == PwmPolicyWait); // old PEP: retain safe F0
    assert(step(&m, R5_FLAGS | SUNXI_PEP_PWM2_STATUS_INITIAL_D0_PROOF_ALLOWED, 0, 1) ==
        PwmPolicyEnroll); // 0x227 qualifies typed initial-D0 handoff
    assert(!PwmPolicyInitialD0Proof(
        (R5_FLAGS & ~SUNXI_PEP_PWM2_STATUS_DEVICE_STARTED) |
        SUNXI_PEP_PWM2_STATUS_INITIAL_D0_PROOF_ALLOWED,
        0, 1, 1, 1, 1, 1, 1, 0)); // inconsistent status cannot authorize a handoff
    assert(sizeof(SUNXI_PEP_PWM2_ENROLL_V1) == 16u);
    SUNXI_PEP_PWM2_ENROLL_V1 typed = {
        sizeof(typed), SUNXI_PEP_PWM2_ENROLL_VERSION,
        SUNXI_PEP_PWM2_ENROLL_INITIAL_D0, 0
    };
    assert(typed.Size == 16u && typed.Version == 1u && typed.Flags == 1u &&
        typed.Reserved == 0u);
    assert(!PwmPolicyInitialD0Proof(R5_FLAGS | SUNXI_PEP_PWM2_STATUS_INITIAL_D0_PROOF_ALLOWED,
        0, 1, 1, 1, 1, 1, 0, 0)); // no component hold means no MMIO handoff
    assert(!PwmPolicyInitialD0Proof(R5_FLAGS | SUNXI_PEP_PWM2_STATUS_INITIAL_D0_PROOF_ALLOWED,
        0, 1, 1, 0, 1, 1, 1, 0)); // no local D0
    assert(!PwmPolicyInitialD0Proof(R5_FLAGS | SUNXI_PEP_PWM2_STATUS_INITIAL_D0_PROOF_ALLOWED,
        SUNXI_PEP_DISABLE_PWM2_ENROLL, 1, 1, 1, 1, 1, 1, 0));
    assert(m.wdfHold && m.componentHold && !m.f1);
    assert(step(&m, READY | SUNXI_PEP_PWM2_STATUS_ENROLLED |
        SUNXI_PEP_PWM2_STATUS_ALLOW_F1, 0, 1) == PwmPolicyWait);
    assert(m.wdfHold && m.componentHold && !m.f1); // bounded retry keeps F0
    assert(step(&m, RUNNING, 0, 1) == PwmPolicyReleaseF1);
    assert(!m.wdfHold && !m.componentHold && m.f1);

    m = (MODEL){.d0=1,.wdfHold=1,.componentHold=1};
    assert(step(&m, READY | SUNXI_PEP_PWM2_STATUS_ENROLLED, SUNXI_PEP_DISABLE_PWM2_F1, 1) == PwmPolicyHoldF0);
    assert(m.wdfHold && m.componentHold && !m.f1); // A1 diagnostic enroll holds F0

    m.d0 = 0;
    assert(step(&m, RUNNING, 0, 1) == PwmPolicyWait); // Dx never releases early
    m.enrolled = 0; m.d0 = 1; m.wdfHold = m.componentHold = 1;
    assert(step(&m, READY, 0, 1) == PwmPolicyEnroll); // authorized D0 restart re-enrolls
    assert(m.wdfHold && m.componentHold);

    m.fault = 1;
    assert(step(&m, RUNNING, 0, 1) == PwmPolicyQuarantine); // surprise/fault no release
    assert(m.wdfHold && m.componentHold && !m.f1);

    m = (MODEL){.d0=1,.wdfHold=1,.componentHold=1};
    assert(step(&m, READY, SUNXI_PEP_DISABLE_DPM, 1) == PwmPolicyDisabled);
    assert(m.wdfHold && m.componentHold && !m.f1); // policy veto retains safe F0
    assert(!PwmPolicyNeedsDisarm(0, 0)); // no enrollment attempt: unsupported peer is baseline-safe
    assert(PwmPolicyNeedsDisarm(1, 0));
    assert(PwmPolicyNeedsDisarm(0, 1)); // Enroll succeeded but confirmation query failed
    assert(PwmPolicyRetryAllowed(0, 1, 1, 1, 1, 1, 0, 0));
    assert(!PwmPolicyRetryAllowed(SUNXI_PWM2_RETRY_LIMIT, 1, 1, 1, 1, 1, 0, 0));
    assert(!PwmPolicyRetryAllowed(0, 0, 1, 1, 1, 1, 0, 0)); // permanent status
    assert(!PwmPolicyRetryAllowed(0, 1, 1, 1, 1, 1, 1, 0)); // fault
    assert(!PwmPolicyRetryAllowed(0, 1, 1, 1, 1, 1, 0, SUNXI_PEP_DISABLE_PWM2_ENROLL));
    assert(!PwmPolicyRetryAllowed(0, 1, 1, 1, 0, 1, 0, 0)); // outside D0
    puts("PWM2 status gating, F0 hold, bounded retry, D0 restart and quarantine: PASS");
}
