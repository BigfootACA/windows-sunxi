#pragma once
/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "adapter.hxx"

namespace sunxi_vidpn {

struct Graph {
    const DXGK_VIDPN_INTERFACE *Api;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *Paths;
    D3DKMDT_HVIDPNTOPOLOGY Topology;
    SIZE_T Count;
};

NTSTATUS Open(Adapter *a, D3DKMDT_HVIDPN v, Graph *g);
D3DKMDT_VIDPN_PRESENT_PATH_ROTATION NormalizeRotation(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION r);
bool PathValid(const Adapter *a, const D3DKMDT_VIDPN_PRESENT_PATH &p);
D3DKMDT_VIDEO_SIGNAL_INFO SignalFromTiming(const DOD_TIMING &t);

} // namespace sunxi_vidpn
