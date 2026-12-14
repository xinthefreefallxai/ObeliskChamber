// SPDX-License-Identifier: GPL-3.0-or-later
// The host time zone rule (services/timezone.cpp make_host_rule): on Linux it is sampled from the C library's zone (TZ / /etc/localtime).
// Checks offsets, DST flags and abbreviations around known instants for a zone with DST, one without, and a numeric abbreviation.
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

#include "nxrt/os/proc.h"
#include "test_framework.h"
#include "timezone.h"
NXTEST_GROUP(os_tz)

using namespace nxrt::services::tz;

#ifdef _WIN32
// Windows builds the host rule from GetDynamicTimeZoneInformation (the zone set in Windows), not from TZ, so these zone checks
// cannot pick a zone there.
NXTEST(zones_need_tz) { nxtest::skip("the Windows host rule comes from the system zone, not TZ"); }
#else
namespace {
struct Zone {
    std::vector<uint8_t> rule = std::vector<uint8_t>(kRuleSize);
    std::string name;
    bool ok = false;
    explicit Zone(const char* tz) {
        nxrt::os::setenv_utf8("TZ", tz);
        tzset();
        ok = make_host_rule(rule.data(), &name);
    }
    CalendarAdditionalInfo at(int64_t posix, CalendarTime* cal = nullptr) const {
        CalendarTime c{};
        CalendarAdditionalInfo info{};
        to_calendar(rule.data(), posix, &c, &info);
        if (cal) *cal = c;
        return info;
    }
};
}  // namespace

NXTEST(zone_with_dst) {
    Zone z("Europe/Paris");
    REQUIRE(z.ok);
    CHECK(z.name == "Europe/Paris");
    CalendarTime cal{};
    const CalendarAdditionalInfo winter = z.at(1705320000, &cal);   // 2024-01-15 12:00 UTC
    CHECK_EQ(winter.utc_offset, 3600);
    CHECK_EQ(winter.is_dst, 0);
    CHECK(std::string(winter.tz_name) == "CET");
    CHECK_EQ(int(cal.hour), 13);
    const CalendarAdditionalInfo summer = z.at(1721044800);         // 2024-07-15 12:00 UTC
    CHECK_EQ(summer.utc_offset, 7200);
    CHECK_EQ(summer.is_dst, 1);
    CHECK(std::string(summer.tz_name) == "CEST");
    // the switch: 2024-03-31 01:00 UTC is the exact second
    CHECK_EQ(z.at(1711846799).utc_offset, 3600);
    CHECK_EQ(z.at(1711846800).utc_offset, 7200);
}

NXTEST(zone_without_dst_and_numeric_abbreviation) {
    Zone sp("America/Sao_Paulo");
    REQUIRE(sp.ok);
    const CalendarAdditionalInfo i = sp.at(1705320000);
    CHECK_EQ(i.utc_offset, -3 * 3600);
    CHECK(std::string(i.tz_name) == "-03");
    Zone utc("UTC");
    REQUIRE(utc.ok);
    CHECK_EQ(utc.at(1705320000).utc_offset, 0);
    Zone ny("America/New_York");
    REQUIRE(ny.ok);
    CHECK_EQ(ny.at(1705320000).utc_offset, -5 * 3600);
    CHECK_EQ(ny.at(1721044800).utc_offset, -4 * 3600);
}
#endif  // _WIN32
