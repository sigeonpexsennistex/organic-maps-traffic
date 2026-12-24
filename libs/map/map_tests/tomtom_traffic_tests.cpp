#include "testing/testing.hpp"

#include "map/tomtom_traffic_helpers.hpp"
#include "map/tomtom_traffic_tile_provider.hpp"

#include "platform/settings.hpp"


#include "traffic/speed_groups.hpp"

#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace tomtom_traffic_tests
{
using namespace tomtom_traffic;
using traffic::SpeedGroup;

UNIT_TEST(TomTomTrafficLineWidthZoom_UsesDisplayZoom)
{
  TEST_EQUAL(TrafficLineWidthZoom(19, 15), 19, ());
  TEST_EQUAL(TrafficLineWidthZoom(0, 15), 15, ());
  TEST_EQUAL(TrafficLineWidthZoom(99, 15), scales::GetUpperStyleScale(), ());
  TEST_EQUAL(TrafficLineWidthZoom(-1, 0), 1, ());
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

namespace
{
void AppendVarint(std::string & out, uint64_t value)
{
  do
  {
    uint8_t byte = static_cast<uint8_t>(value & 0x7f);
    value >>= 7;
    if (value != 0)
      byte |= 0x80;
    out.push_back(static_cast<char>(byte));
  } while (value != 0);
}

void AppendBytesField(std::string & out, uint32_t const field, std::string_view const bytes)
{
  AppendVarint(out, (static_cast<uint64_t>(field) << 3) | 2);
  AppendVarint(out, bytes.size());
  out.append(bytes);
}

void AppendVarintField(std::string & out, uint32_t const field, uint64_t const value)
{
  AppendVarint(out, static_cast<uint64_t>(field) << 3);
  AppendVarint(out, value);
}

std::string PackVarints(std::vector<uint32_t> const & values)
{
  std::string out;
  for (uint32_t const value : values)
    AppendVarint(out, value);
  return out;
}

std::string StringValue(std::string_view const value)
{
  std::string out;
  AppendBytesField(out, 1, value);
  return out;
}

std::string DoubleValue(double const value)
{
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  std::string out;
  AppendVarint(out, (3u << 3) | 1);
  for (uint32_t i = 0; i < 8; ++i)
    out.push_back(static_cast<char>((bits >> (i * 8)) & 0xff));
  return out;
}

std::string BoolValue(bool const value)
{
  std::string out;
  AppendVarintField(out, 7, value ? 1 : 0);
  return out;
}

// Builds one line feature for a "Traffic flow" layer. The feature runs from (0, 0) to (100, 100)
// in extent coordinates, with a single tag pair per entry in |keys| and |values|.
std::string TrafficFlowTile(std::vector<std::string> const & keys, std::vector<std::string> const & values)
{
  std::vector<uint32_t> tags;
  for (uint32_t i = 0; i < keys.size(); ++i)
  {
    tags.push_back(i);
    tags.push_back(i);
  }

  // MVT geometry: MoveTo(1) at (0, 0), LineTo(1) to (100, 100) zig-zag encoded.
  std::vector<uint32_t> const geometry = {9, 0, 0, 10, 200, 200};
  std::string feature;
  AppendVarintField(feature, 3, 2 /* LINESTRING */);
  AppendBytesField(feature, 2, PackVarints(tags));
  AppendBytesField(feature, 4, PackVarints(geometry));

  std::string layer;
  AppendBytesField(layer, 1, "Traffic flow");
  AppendBytesField(layer, 2, feature);
  for (std::string const & key : keys)
    AppendBytesField(layer, 3, key);
  for (std::string const & value : values)
    AppendBytesField(layer, 4, value);
  AppendVarintField(layer, 5, 4096);

  std::string tile;
  AppendBytesField(tile, 3, layer);
  return tile;
}

}  // namespace

// ---------------------------------------------------------------------------
// SpeedGroupForTrafficLevel — boundary and interior values
// ---------------------------------------------------------------------------

UNIT_TEST(TomTomTraffic_SpeedGroup_Red)
{
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.0),   SpeedGroup::G0, ());
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.10),  SpeedGroup::G0, ());
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.249), SpeedGroup::G0, ());
}

UNIT_TEST(TomTomTraffic_SpeedGroup_RedOrangeBoundary)
{
  // 0.25 is the first orange value, 0.249... is still red.
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.25), SpeedGroup::G1, ());
}

UNIT_TEST(TomTomTraffic_SpeedGroup_Orange)
{
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.40), SpeedGroup::G1, ());
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.466), SpeedGroup::G1, ());  // real-world logcat value
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.549), SpeedGroup::G1, ());
}

UNIT_TEST(TomTomTraffic_SpeedGroup_OrangeYellowBoundary)
{
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.55), SpeedGroup::G3, ());
}

UNIT_TEST(TomTomTraffic_SpeedGroup_Yellow)
{
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.60), SpeedGroup::G3, ());
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.65), SpeedGroup::G3, ());
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.749), SpeedGroup::G3, ());
}

UNIT_TEST(TomTomTraffic_SpeedGroup_YellowGreenBoundary)
{
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.75), SpeedGroup::G5, ());
}

UNIT_TEST(TomTomTraffic_SpeedGroup_Green)
{
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.80), SpeedGroup::G5, ());
  TEST_EQUAL(SpeedGroupForTrafficLevel(0.966), SpeedGroup::G5, ());  // real-world logcat value
  TEST_EQUAL(SpeedGroupForTrafficLevel(1.00), SpeedGroup::G5, ());
}

// ---------------------------------------------------------------------------
// SpeedGroupForRoutingSection — magnitude beats category
// ---------------------------------------------------------------------------

UNIT_TEST(TomTomRouting_JAM_Magnitude3_Red)
{
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 3.0), SpeedGroup::G0, ());
}

UNIT_TEST(TomTomRouting_JAM_Magnitude2_Orange)
{
  // magnitude=2 (moderate delay) must return orange, not red.
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 2.0), SpeedGroup::G1, ());
}

UNIT_TEST(TomTomRouting_JAM_Magnitude1_Yellow)
{
  // magnitude=1 (minor delay) must return yellow, not red.
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 1.0), SpeedGroup::G3, ());
}

UNIT_TEST(TomTomRouting_KnownMagnitude_BeatsTimeRatio)
{
  // TomTom's 1/2/3 magnitude labels describe the delay severity. The response's cumulative-time
  // ratio must not turn a minor delay green or a moderate delay red.
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 1.0, 400.0, 300.0), SpeedGroup::G3, ());
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 2.0, 100.0, 20.0), SpeedGroup::G1, ());
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 3.0, 400.0, 300.0), SpeedGroup::G0, ());
}

UNIT_TEST(TomTomRouting_UndefinedMagnitude_UsesDelayRatio)
{
  // magnitude=4 means undefined/indefinite, not automatically major. A zero-delay road-work
  // section must not be painted red; a genuinely slow one still is.
  TEST_EQUAL(SpeedGroupForRoutingSection("ROAD_WORK", 4.0, 100.0, 100.0), SpeedGroup::G5, ());
  TEST_EQUAL(SpeedGroupForRoutingSection("ROAD_WORK", 4.0, 100.0, 10.0), SpeedGroup::G0, ());
}

UNIT_TEST(TomTomRouting_JAM_Magnitude0_Red)
{
  // magnitude=0 (unknown) falls back to category: JAM → red.
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 0.0), SpeedGroup::G0, ());
}

UNIT_TEST(TomTomRouting_RoadClosure_AlwaysRed)
{
  TEST_EQUAL(SpeedGroupForRoutingSection("ROAD_CLOSURE", 1.0), SpeedGroup::G0, ());
  TEST_EQUAL(SpeedGroupForRoutingSection("ROAD_CLOSURE", 0.0), SpeedGroup::G0, ());
}

UNIT_TEST(TomTomRouting_HeavyTraffic_Orange)
{
  TEST_EQUAL(SpeedGroupForRoutingSection("HEAVY_TRAFFIC", 0.0), SpeedGroup::G1, ());
}

UNIT_TEST(TomTomRouting_SlowTraffic_Yellow)
{
  TEST_EQUAL(SpeedGroupForRoutingSection("SLOW_TRAFFIC", 0.0), SpeedGroup::G3, ());
}

UNIT_TEST(TomTomRouting_Other_NoMagnitude_Green)
{
  TEST_EQUAL(SpeedGroupForRoutingSection("OTHER", 0.0), SpeedGroup::G5, ());
}

UNIT_TEST(TomTomRouting_Other_Magnitude3_Red)
{
  // Unknown category with major magnitude → red.
  TEST_EQUAL(SpeedGroupForRoutingSection("OTHER", 3.0), SpeedGroup::G0, ());
}

// ---------------------------------------------------------------------------
// SpeedGroupForRoutingSection — time-ratio path
// ---------------------------------------------------------------------------

UNIT_TEST(TomTomRouting_TimeRatio_FreeFlow)
{
  // noTraffic=100s, travel=105s → ratio≈0.952 → green
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 0.0, 105.0, 100.0), SpeedGroup::G5, ());
}

UNIT_TEST(TomTomRouting_TimeRatio_SlightDelay)
{
  // noTraffic=100s, travel=140s → ratio≈0.714 → yellow (≥0.55, <0.75)
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 0.0, 140.0, 100.0), SpeedGroup::G3, ());
}

UNIT_TEST(TomTomRouting_TimeRatio_ModerateDelay)
{
  // noTraffic=100s, travel=250s → ratio=0.4 → orange (≥0.25, <0.55)
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 0.0, 250.0, 100.0), SpeedGroup::G1, ());
}

UNIT_TEST(TomTomRouting_TimeRatio_SevereDelay)
{
  // noTraffic=100s, travel=500s → ratio=0.2 → red (<0.25)
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 0.0, 500.0, 100.0), SpeedGroup::G0, ());
}

UNIT_TEST(TomTomRouting_TimeRatio_RoadClosureOverride)
{
  // ROAD_CLOSURE always red regardless of times.
  TEST_EQUAL(SpeedGroupForRoutingSection("ROAD_CLOSURE", 0.0, 140.0, 100.0), SpeedGroup::G0, ());
}

UNIT_TEST(TomTomRouting_TimeRatio_MissingTimes_FallsBackToMagnitude)
{
  // Times absent (0,0) → magnitude path: magnitude=2 → orange.
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 2.0, 0.0, 0.0), SpeedGroup::G1, ());
}

UNIT_TEST(TomTomRouting_TimeRatio_ZeroTravelTime_FallsBackToCategory)
{
  // travelTimeSec=0 makes the ratio undefined → fall back to category: JAM → red.
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 0.0, 0.0, 100.0), SpeedGroup::G0, ());
}

UNIT_TEST(TomTomRouting_TimeRatio_BeatsBoundaryThresholds)
{
  // Exactly at the G5/G3 boundary (ratio=0.75) → green.
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 0.0, 400.0, 300.0), SpeedGroup::G5, ());
  // Just below (ratio≈0.749) → yellow.
  TEST_EQUAL(SpeedGroupForRoutingSection("JAM", 0.0, 401.0, 300.0), SpeedGroup::G3, ());
}

// ---------------------------------------------------------------------------
// Monthly TomTom key quota
// ---------------------------------------------------------------------------

UNIT_TEST(TomTomQuota_FirstKeyWithQuota)
{
  std::vector<uint32_t> const used{0, 0, 0};
  auto const index = TomTomFirstKeyWithQuota(used, 0, 190000);
  TEST(index.has_value(), ());
  TEST_EQUAL(*index, 0u, ());
}

UNIT_TEST(TomTomQuota_LastAllowedRequestStillAvailable)
{
  std::vector<uint32_t> const used{189999, 190000, 190000};
  auto const index = TomTomFirstKeyWithQuota(used, 0, 190000);
  TEST(index.has_value(), ());
  TEST_EQUAL(*index, 0u, ());
}

UNIT_TEST(TomTomQuota_SkipsKeyAtLimit)
{
  std::vector<uint32_t> const used{190000, 0, 0};
  auto const index = TomTomFirstKeyWithQuota(used, 0, 190000);
  TEST(index.has_value(), ());
  TEST_EQUAL(*index, 1u, ());
}

UNIT_TEST(TomTomQuota_WrapsToEarlierKey)
{
  std::vector<uint32_t> const used{5, 190000, 190000};
  auto const index = TomTomFirstKeyWithQuota(used, 1, 190000);
  TEST(index.has_value(), ());
  TEST_EQUAL(*index, 0u, ());
}

UNIT_TEST(TomTomQuota_StartsAtRequestedKey)
{
  std::vector<uint32_t> const used{0, 0, 0};
  auto const index = TomTomFirstKeyWithQuota(used, 2, 190000);
  TEST(index.has_value(), ());
  TEST_EQUAL(*index, 2u, ());
}

UNIT_TEST(TomTomQuota_AllKeysExhausted)
{
  std::vector<uint32_t> const used{190000, 190000, 190000};
  TEST(!TomTomFirstKeyWithQuota(used, 0, 190000).has_value(), ());
}

UNIT_TEST(TomTomQuota_EmptyKeyList)
{
  std::vector<uint32_t> const used;
  TEST(!TomTomFirstKeyWithQuota(used, 0, 190000).has_value(), ());
  TEST(!TomTomFirstKeyWithQuota(used, 0, 0).has_value(), ());
}

UNIT_TEST(TomTomQuota_MonthlySettingKey)
{
  TEST_EQUAL(TomTomMonthlyQuotaKey("prefix", "2026-12", 2), "prefix:2026-12:2", ());
}

UNIT_TEST(TomTomQuota_SettingsRoundTrip)
{
  std::string const key = TomTomMonthlyQuotaKey("TomTomTrafficQuotaTest", "2000-01", 0);
  settings::Set(key, 123u);
  uint32_t stored = 0;
  TEST(settings::Get(key, stored), ());
  TEST_EQUAL(stored, 123u, ());
  settings::Delete(key);
}

// ---------------------------------------------------------------------------
// Traffic flow MVT parser — Orbis v2 and legacy tag names
// ---------------------------------------------------------------------------

UNIT_TEST(TomTomTraffic_ParseOrbisFlowTags)
{
  auto const data = TrafficFlowTile({"relative_speed", "road_category", "part_of_two_way_road"},
                                    {DoubleValue(0.4), StringValue("motorway"), BoolValue(true)});
  std::vector<TomTomTrafficLine> lines;
  TEST(ParseTrafficVectorTileForTests(data, df::TileKey(0, 0, 12), lines), ());
  TEST_EQUAL(lines.size(), 1u, ());
  TEST_ALMOST_EQUAL_ABS(lines[0].m_trafficLevel, 0.4, 1e-9, ());
  TEST_EQUAL(lines[0].m_roadType, "motorway", ());
  TEST(lines[0].m_oneSide, ());
  TEST_EQUAL(lines[0].m_points.size(), 2u, ());
}

UNIT_TEST(TomTomTraffic_ParseLegacyFlowTags)
{
  auto const data = TrafficFlowTile({"traffic_level", "road_type", "traffic_road_coverage"},
                                    {DoubleValue(0.4), StringValue("Motorway"), StringValue("one_side")});
  std::vector<TomTomTrafficLine> lines;
  TEST(ParseTrafficVectorTileForTests(data, df::TileKey(0, 0, 12), lines), ());
  TEST_EQUAL(lines.size(), 1u, ());
  TEST_ALMOST_EQUAL_ABS(lines[0].m_trafficLevel, 0.4, 1e-9, ());
  TEST_EQUAL(lines[0].m_roadType, "Motorway", ());
  TEST(lines[0].m_oneSide, ());
}

UNIT_TEST(TomTomTraffic_ParseRoadClosure)
{
  auto const data =
      TrafficFlowTile({"relative_speed", "road_closure"}, {DoubleValue(0.8), BoolValue(true)});
  std::vector<TomTomTrafficLine> lines;
  TEST(ParseTrafficVectorTileForTests(data, df::TileKey(0, 0, 12), lines), ());
  TEST_EQUAL(lines.size(), 1u, ());
  TEST_EQUAL(lines[0].m_trafficLevel, 0.0, ());
}

UNIT_TEST(TomTomTraffic_ParseRejectsTruncatedTile)
{
  std::vector<TomTomTrafficLine> lines;
  std::string const truncated = std::string("\x1a\x05", 2);
  TEST(!ParseTrafficVectorTileForTests(truncated, df::TileKey(0, 0, 12), lines), ());
}

// ---------------------------------------------------------------------------
// Request generation tracker — the cancellation race
// ---------------------------------------------------------------------------

UNIT_TEST(TomTomRequestTracker_CancelledGenerationCannotFinishNewRequest)
{
  TomTomRequestTracker tracker;
  df::TileKey const tile(0, 0, 17);
  uint64_t const oldGeneration = tracker.Start(tile);
  tracker.Cancel(tile);
  uint64_t const newGeneration = tracker.Start(tile);

  TEST_NOT_EQUAL(oldGeneration, newGeneration, ());
  TEST(tracker.IsActive(tile), ());
  TEST(!tracker.Finish(tile, oldGeneration), ());
  TEST(tracker.IsActive(tile), ());
  TEST(tracker.Finish(tile, newGeneration), ());
  TEST(!tracker.IsActive(tile), ());
  TEST(!tracker.Finish(tile, newGeneration), ());
}

}  // namespace tomtom_traffic_tests
