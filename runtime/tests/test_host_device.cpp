// SPDX-License-Identifier: GPL-3.0-or-later
// Handheld board detection (src/host_device.cpp). Cases from fefw-recomp #325 (metrist38).
#include "nxrt/host_device.h"
#include "test_framework.h"

NXTEST_GROUP(host_device)

NXTEST(board_detection_matches_known_handhelds) {
    // Steam Deck LCD / OLED
    CHECK(nxrt::host_board_is_handheld("Jupiter", ""));
    CHECK(nxrt::host_board_is_handheld("Galileo", "Valve"));
    CHECK(nxrt::host_board_is_handheld("  JUPITER  ", nullptr));
    // Lenovo Legion Go S (SKU product code, the model in the family)
    CHECK(nxrt::host_board_is_handheld("83N6", "Legion Go S 8APU1"));
    CHECK(nxrt::host_board_is_handheld("", "legion go s"));
    // ASUS ROG Ally / Ally X
    CHECK(nxrt::host_board_is_handheld("ROG Ally RC71L_RC71L", "ROG Ally"));
    CHECK(nxrt::host_board_is_handheld("ROG Ally X RC72LA_RC72LA", "ROG Ally"));
    CHECK(nxrt::host_board_is_handheld("", "ROG Ally"));
    // Lenovo Legion Go / Go 2 (the model in the version or the family)
    CHECK(nxrt::host_board_is_handheld("83E1", "", "Legion Go 8APU1"));
    CHECK(nxrt::host_board_is_handheld("83N0", "Legion Go 8ASP2", nullptr));
    // ASUS ROG Xbox Ally / Ally X, MSI Claw
    CHECK(nxrt::host_board_is_handheld("ROG Xbox Ally X RC73XA_RC73XA", ""));
    CHECK(nxrt::host_board_is_handheld("Claw 8 AI+ A2VM", ""));
    CHECK(nxrt::host_board_is_handheld("Claw A8 BZ2EM", ""));
    // desktop and laptop boards do not match
    CHECK(!nxrt::host_board_is_handheld("82WQ", "Legion Pro 7 16IRX8H", "Legion Pro 7 16IRX8H"));
    CHECK(!nxrt::host_board_is_handheld("Vector GP68HX 13VH", "Vector", "REV:1.0"));
    CHECK(!nxrt::host_board_is_handheld("System Product Name", "ASUS ROG STRIX"));
    CHECK(!nxrt::host_board_is_handheld("ROG Zephyrus G14", "ROG Zephyrus"));
    CHECK(!nxrt::host_board_is_handheld("B550-A PRO", "To be filled by O.E.M."));
    CHECK(!nxrt::host_board_is_handheld("", ""));
    CHECK(!nxrt::host_board_is_handheld(nullptr, nullptr));
}
