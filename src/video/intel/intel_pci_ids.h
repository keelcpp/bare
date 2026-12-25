#pragma once

#include "keel/bare/intel_gpu.h"

namespace keel::bare::intel_detail {

inline constexpr IntelSkuInfo kIntelGpuTable[] = {
    // Gen9 / Gen9.5 (Skylake, Kaby Lake, Coffee Lake, Comet Lake) — zero firmware required
    {0x1912u, IntelGen::Gen9, false, "Intel HD 530 (Gen9 SKL)"},
    {0x1916u, IntelGen::Gen9, false, "Intel HD 520 (Gen9 SKL)"},
    {0x191Bu, IntelGen::Gen9, false, "Intel HD 530 (Gen9 SKL-H)"},
    {0x1926u, IntelGen::Gen9, false, "Intel Iris 540 (Gen9 SKL)"},
    {0x5912u, IntelGen::Gen9, false, "Intel HD 630 (Gen9.5 KBL)"},
    {0x5916u, IntelGen::Gen9, false, "Intel HD 620 (Gen9.5 KBL)"},
    {0x5917u, IntelGen::Gen9, false, "Intel UHD 620 (Gen9.5 KBL-R)"},
    {0x591Bu, IntelGen::Gen9, false, "Intel HD 630 (Gen9.5 KBL-H)"},
    {0x3E92u, IntelGen::Gen9, false, "Intel UHD 630 (Gen9.5 CFL)"},
    {0x3E9Bu, IntelGen::Gen9, false, "Intel UHD 630 (Gen9.5 CFL-H)"},
    {0x3EA0u, IntelGen::Gen9, false, "Intel UHD 620 (Gen9.5 WHL)"},
    {0x9B41u, IntelGen::Gen9, false, "Intel UHD (Gen9.5 CML)"},
    {0x9BC4u, IntelGen::Gen9, false, "Intel UHD (Gen9.5 CML-H)"},
    {0x9BC5u, IntelGen::Gen9, false, "Intel UHD 630 (Gen9.5 CML)"},
    {0x9BC8u, IntelGen::Gen9, false, "Intel UHD 630 (Gen9.5 CML-S)"},

    // Gen11 (Ice Lake) — zero firmware required
    {0x8A52u, IntelGen::Gen11, false, "Intel Iris Plus G7 (Gen11 ICL)"},
    {0x8A56u, IntelGen::Gen11, false, "Intel UHD G1 (Gen11 ICL)"},
    {0x8A5Au, IntelGen::Gen11, false, "Intel Iris Plus G4 (Gen11 ICL)"},
    {0x8A5Cu, IntelGen::Gen11, false, "Intel Iris Plus G7 (Gen11 ICL)"},

    // Gen12 / Xe (Tiger Lake, Alder Lake, Raptor Lake) — Execlist mode (optional GuC)
    {0x9A40u, IntelGen::Gen12, false, "Intel Iris Xe (Gen12 TGL)"},
    {0x9A49u, IntelGen::Gen12, false, "Intel Iris Xe (Gen12 TGL)"},
    {0x9A60u, IntelGen::Gen12, false, "Intel UHD (Gen12 TGL-H)"},
    {0x9A78u, IntelGen::Gen12, false, "Intel UHD (Gen12 TGL)"},
    {0x4680u, IntelGen::Gen12, false, "Intel UHD 770 (Gen12 ADL-S)"},
    {0x4682u, IntelGen::Gen12, false, "Intel UHD 730 (Gen12 ADL-S)"},
    {0x4690u, IntelGen::Gen12, false, "Intel UHD 770 (Gen12 ADL-S)"},
    {0x4692u, IntelGen::Gen12, false, "Intel UHD 730 (Gen12 ADL-S)"},
    {0x46A6u, IntelGen::Gen12, false, "Intel Iris Xe (Gen12 ADL-P)"},
    {0x46A8u, IntelGen::Gen12, false, "Intel Iris Xe (Gen12 ADL-P)"},
    {0xA780u, IntelGen::Gen12, false, "Intel UHD 770 (Gen12 RPL-S)"},
    {0xA782u, IntelGen::Gen12, false, "Intel UHD 730 (Gen12 RPL-S)"},
    {0xA7A0u, IntelGen::Gen12, false, "Intel Iris Xe (Gen12 RPL-P)"},
    {0xA7A1u, IntelGen::Gen12, false, "Intel Iris Xe (Gen12 RPL-P)"},
};

} // namespace keel::bare::intel_detail
