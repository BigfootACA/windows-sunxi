/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "../sunxi_pep/pep_pwm2_contract.h"
#include "../../lib/sunxi_common/sunxi_pep_features.h"

#define SUNXI_PWM2_RETRY_LIMIT 8u
#define SUNXI_PWM2_RETRY_DELAY_MS 250u

typedef enum {
    PwmPolicyQuarantine = 0,
    PwmPolicyDisabled,
    PwmPolicyWait,
    PwmPolicyBusy,
    PwmPolicyEnroll,
    PwmPolicyHoldF0,
    PwmPolicyReleaseF1
} PWM_POLICY_DECISION;

static inline int PwmPolicyInitialD0Proof(ULONG pepFlags, ULONGLONG localMask,
    int fxConfigured, int candidate, int inD0, int hasPoHandle,
    int wdfHold, int componentHold, int fault)
{
    const ULONG hazards = SUNXI_PEP_PWM2_STATUS_ENROLLED |
        SUNXI_PEP_PWM2_STATUS_FAULTED | SUNXI_PEP_PWM2_STATUS_BLOCKED |
        SUNXI_PEP_PWM2_STATUS_OWNS_OFF | SUNXI_PEP_PWM2_STATUS_IN_D0;
    const ULONG ready = SUNXI_PEP_PWM2_STATUS_INITIAL_D0_PROOF_ALLOWED |
        SUNXI_PEP_PWM2_STATUS_ALLOW_ENROLL | SUNXI_PEP_PWM2_STATUS_BACKEND_READY |
        SUNXI_PEP_PWM2_STATUS_DEVICE_STARTED;
    return (pepFlags & ready) == ready &&
        (pepFlags & hazards) == 0 &&
        !(localMask & (SUNXI_PEP_DISABLE_DPM | SUNXI_PEP_DISABLE_PWM2_ENROLL)) &&
        fxConfigured && candidate && inD0 && hasPoHandle &&
        wdfHold && componentHold && !fault;
}

static inline PWM_POLICY_DECISION PwmPolicyEvaluate(ULONG pepFlags,
    ULONGLONG localMask, int inD0, int initialD0Proof, int allOff, int fault)
{
    if (fault || (pepFlags & (SUNXI_PEP_PWM2_STATUS_FAULTED |
        SUNXI_PEP_PWM2_STATUS_OWNS_OFF))) return PwmPolicyQuarantine;
    if ((localMask & (SUNXI_PEP_DISABLE_DPM | SUNXI_PEP_DISABLE_PWM2_ENROLL)) ||
        !(pepFlags & SUNXI_PEP_PWM2_STATUS_ALLOW_ENROLL) ||
        (pepFlags & SUNXI_PEP_PWM2_STATUS_BLOCKED)) return PwmPolicyDisabled;
    if (!inD0 || !(pepFlags & SUNXI_PEP_PWM2_STATUS_BACKEND_READY) ||
        (!(pepFlags & SUNXI_PEP_PWM2_STATUS_IN_D0) && !initialD0Proof))
        return PwmPolicyWait;
    if (!allOff) return PwmPolicyBusy;
    if (!(pepFlags & SUNXI_PEP_PWM2_STATUS_ENROLLED)) return PwmPolicyEnroll;
    if (!(pepFlags & SUNXI_PEP_PWM2_STATUS_ALLOW_F1) ||
        (localMask & SUNXI_PEP_DISABLE_PWM2_F1)) return PwmPolicyHoldF0;
    if (!(pepFlags & SUNXI_PEP_PWM2_STATUS_DEVICE_STARTED)) return PwmPolicyWait;
    return PwmPolicyReleaseF1;
}

static inline int PwmPolicyRetryAllowed(ULONG retryCount, int transient,
    int hasTimer, int candidate, int inD0, int hasPoHandle, int fault,
    ULONGLONG localMask)
{
    return transient && retryCount < SUNXI_PWM2_RETRY_LIMIT && hasTimer &&
        candidate && inD0 && hasPoHandle && !fault &&
        !(localMask & (SUNXI_PEP_DISABLE_DPM | SUNXI_PEP_DISABLE_PWM2_ENROLL));
}

static inline int PwmPolicyNeedsDisarm(int enrolled, int mayHaveEnrolled)
{
    return enrolled || mayHaveEnrolled;
}
