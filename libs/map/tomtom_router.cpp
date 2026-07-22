#include "map/tomtom_router.hpp"

#include "platform/http_client.hpp"
#include "platform/settings.hpp"

#include "routing/route.hpp"
#include "routing/routing_helpers.hpp"

#include "geometry/mercator.hpp"

#include "base/logging.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace
{
double constexpr kRouteRequestTimeoutSec = 15.0;
double constexpr kFlowSegmentRequestTimeoutSec = 2.0;
double constexpr kFlowSampleSpacingM = 1500.0;
size_t constexpr kMaxFlowSamplesPerRoute = 8;
uint32_t constexpr kMaxFlowSegmentRequestsPerDay = 2000;
uint32_t constexpr kMaxNonTileRequestsPerDay = 2400;
std::string_view constexpr kFlowSegmentDateKey = "TomTomRouteFlowDate";
std::string_view constexpr kFlowSegmentCountKey = "TomTomRouteFlowCount";
std::string_view constexpr kNonTileDateKey = "TomTomNonTileDate";
std::string_view constexpr kNonTileCountKey = "TomTomNonTileCount";
std::mutex g_nonTileQuotaMutex;

std::string RouteFlowTodayUtc()
{
  std::time_t const now = std::time(nullptr);
  std::tm utc{};
#if defined(OMIM_OS_WINDOWS)
  gmtime_s(&utc, &now);
#else
  gmtime_r(&now, &utc);
#endif
  std::ostringstream out;
  out << std::put_time(&utc, "%Y-%m-%d");
  return out.str();
}

bool ReserveNonTileRequest(bool flowSegment)
{
  std::lock_guard lock(g_nonTileQuotaMutex);
  std::string const today = RouteFlowTodayUtc();

  std::string nonTileDate;
  uint32_t nonTileCount = 0;
  settings::TryGet(kNonTileDateKey, nonTileDate);
  settings::TryGet(kNonTileCountKey, nonTileCount);
  if (nonTileDate != today)
    nonTileCount = 0;

  std::string flowDate;
  uint32_t flowCount = 0;
  settings::TryGet(kFlowSegmentDateKey, flowDate);
  settings::TryGet(kFlowSegmentCountKey, flowCount);
  if (flowDate != today)
    flowCount = 0;

  // The shared counter was added after the Flow-only counter. On the upgrade day, never forget
  // Flow requests already made by the older build.
  nonTileCount = std::max(nonTileCount, flowCount);
  if (nonTileCount >= kMaxNonTileRequestsPerDay ||
      (flowSegment && flowCount >= kMaxFlowSegmentRequestsPerDay))
  {
    return false;
  }

  // Reserve before starting HTTP. Failed requests and process restarts therefore cannot bypass
  // either the combined 2,400/day safety cap or the Flow-specific 2,000/day cap.
  settings::Set(kNonTileDateKey, today);
  settings::Set(kNonTileCountKey, nonTileCount + 1);
  if (flowSegment)
  {
    settings::Set(kFlowSegmentDateKey, today);
    settings::Set(kFlowSegmentCountKey, flowCount + 1);
  }
  return true;
}

bool ReadNumber(std::string_view text, size_t & pos, std::string_view key, double & value)
{
  size_t const keyPos = text.find(key, pos);
  if (keyPos == std::string_view::npos)
    return false;
  pos = keyPos + key.size();
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t'))
    ++pos;
  if (pos >= text.size() || text[pos] != ':')
    return false;
  ++pos;
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t'))
    ++pos;

  char const * const begin = text.data() + pos;
  char * end = nullptr;
  value = std::strtod(begin, &end);
  if (end == begin || !std::isfinite(value))
    return false;
  pos = static_cast<size_t>(end - text.data());
  return true;
}

bool ReadString(std::string_view text, size_t & pos, std::string_view key, std::string_view & value)
{
  size_t const keyPos = text.find(key, pos);
  if (keyPos == std::string_view::npos)
    return false;
  pos = text.find(':', keyPos + key.size());
  if (pos == std::string_view::npos)
    return false;
  pos = text.find('"', pos + 1);
  if (pos == std::string_view::npos)
    return false;
  size_t const begin = ++pos;
  pos = text.find('"', begin);
  if (pos == std::string_view::npos)
    return false;
  value = text.substr(begin, pos - begin);
  ++pos;
  return true;
}

bool ReadFirstStringInArray(std::string_view text, std::string_view key, std::string_view & value)
{
  size_t pos = text.find(key);
  if (pos == std::string_view::npos || (pos = text.find(':', pos + key.size())) == std::string_view::npos ||
      (pos = text.find('[', pos + 1)) == std::string_view::npos)
  {
    return false;
  }

  size_t const arrayEnd = text.find(']', pos + 1);
  size_t const begin = text.find('"', pos + 1);
  if (arrayEnd == std::string_view::npos || begin == std::string_view::npos || begin >= arrayEnd)
    return false;
  size_t const end = text.find('"', begin + 1);
  if (end == std::string_view::npos || end > arrayEnd)
    return false;
  value = text.substr(begin + 1, end - begin - 1);
  return true;
}

bool ReadBool(std::string_view text, size_t & pos, std::string_view key, bool & value)
{
  size_t const keyPos = text.find(key, pos);
  if (keyPos == std::string_view::npos)
    return false;
  pos = text.find(':', keyPos + key.size());
  if (pos == std::string_view::npos)
    return false;
  ++pos;
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t'))
    ++pos;
  if (text.substr(pos, 4) == "true")
  {
    value = true;
    pos += 4;
    return true;
  }
  if (text.substr(pos, 5) == "false")
  {
    value = false;
    pos += 5;
    return true;
  }
  return false;
}

traffic::SpeedGroup ToSpeedGroup(std::string_view simpleCategory, double magnitudeOfDelay)
{
  // TomTom's Calculate Route endpoint reports traffic *incidents*, not its full flow layer.
  // The category says what happened (for example, road work), while magnitudeOfDelay says how
  // much it is affecting the route. Prefer that severity so an "OTHER" incident does not
  // silently become green just because it is not literally named a JAM.
  if (simpleCategory == "JAM" || simpleCategory == "ROAD_CLOSURE")
    return traffic::SpeedGroup::G0;
  if (magnitudeOfDelay == 3.0)
    return traffic::SpeedGroup::G0;
  if (magnitudeOfDelay == 2.0)
    return traffic::SpeedGroup::G1;
  if (magnitudeOfDelay == 1.0)
    return traffic::SpeedGroup::G3;
  if (simpleCategory == "HEAVY_TRAFFIC" || simpleCategory == "QUEUE")
    return traffic::SpeedGroup::G1;
  if (simpleCategory == "SLOW_TRAFFIC")
    return traffic::SpeedGroup::G3;
  return traffic::SpeedGroup::G5;
}

bool ExtractJsonObject(std::string_view text, size_t & pos, std::string_view & object)
{
  while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == ','))
    ++pos;
  if (pos == text.size() || text[pos] != '{')
    return false;

  size_t const begin = pos;
  size_t depth = 0;
  bool inString = false;
  bool escaped = false;
  for (; pos < text.size(); ++pos)
  {
    char const c = text[pos];
    if (inString)
    {
      if (escaped)
        escaped = false;
      else if (c == '\\')
        escaped = true;
      else if (c == '"')
        inString = false;
      continue;
    }
    if (c == '"')
      inString = true;
    else if (c == '{')
      ++depth;
    else if (c == '}' && --depth == 0)
    {
      object = text.substr(begin, pos - begin + 1);
      ++pos;
      return true;
    }
  }
  return false;
}

void ParseTrafficSections(std::string_view response, std::vector<traffic::SpeedGroup> & traffic)
{
  size_t pos = response.find("\"sections\"");
  if (pos == std::string_view::npos)
    return;

  while (true)
  {
    size_t const startPos = response.find("\"startPointIndex\"", pos);
    if (startPos == std::string_view::npos)
      return;
    size_t const nextPos = response.find("\"startPointIndex\"", startPos + 1);
    std::string_view const section = response.substr(startPos, nextPos == std::string_view::npos
                                                                    ? std::string_view::npos
                                                                    : nextPos - startPos);

    size_t sectionPos = 0;
    double startPoint = 0.0;
    double endPoint = 0.0;
    double magnitudeOfDelay = 0.0;
    std::string_view category;
    if (ReadNumber(section, sectionPos, "\"startPointIndex\"", startPoint) &&
        ReadNumber(section, sectionPos, "\"endPointIndex\"", endPoint) &&
        ReadString(section, sectionPos, "\"simpleCategory\"", category))
    {
      // A missing magnitude means "unknown". It should not invent congestion on the route.
      ReadNumber(section, sectionPos, "\"magnitudeOfDelay\"", magnitudeOfDelay);
      size_t const first = static_cast<size_t>(std::max(0.0, startPoint));
      size_t const last = std::min(static_cast<size_t>(std::max(0.0, endPoint)), traffic.size());
      for (size_t i = first; i < last; ++i)
        traffic[i] = ToSpeedGroup(category, magnitudeOfDelay);
    }
    if (nextPos == std::string_view::npos)
      return;
    pos = nextPos;
  }
}

struct RouteProgressPoint
{
  size_t m_pointIndex = 0;
  double m_travelTimeSec = 0.0;
};

bool ParseProgressTimes(std::string_view response, std::vector<m2::PointD> const & points,
                        std::vector<double> & pointTimesSec)
{
  pointTimesSec.clear();

  size_t pos = response.find("\"progress\"");
  if (pos == std::string_view::npos || (pos = response.find('[', pos)) == std::string_view::npos)
    return false;
  ++pos;

  std::vector<RouteProgressPoint> progress;
  while (pos < response.size())
  {
    while (pos < response.size() && (response[pos] == ' ' || response[pos] == '\t' || response[pos] == '\n' ||
                                     response[pos] == ','))
    {
      ++pos;
    }
    if (pos == response.size() || response[pos] == ']')
      break;

    std::string_view progressItem;
    if (!ExtractJsonObject(response, pos, progressItem))
      return false;

    size_t itemPos = 0;
    double pointIndex = 0.0;
    double travelTimeSec = 0.0;
    if (!ReadNumber(progressItem, itemPos, "\"pointIndex\"", pointIndex) ||
        !ReadNumber(progressItem, itemPos, "\"travelTimeInSeconds\"", travelTimeSec))
    {
      return false;
    }

    double const roundedIndex = std::round(pointIndex);
    if (roundedIndex < 0.0 || roundedIndex >= static_cast<double>(points.size()) ||
        std::abs(pointIndex - roundedIndex) > 0.001)
    {
      return false;
    }
    progress.push_back({static_cast<size_t>(roundedIndex), travelTimeSec});
  }

  // Calculate Route always supplies the first and last geometry points. Intermediate entries are
  // intentionally sparse, so interpolate them by their road geometry just as TomTom documents.
  if (progress.size() < 2 || progress.front().m_pointIndex != 0 ||
      progress.back().m_pointIndex != points.size() - 1)
  {
    return false;
  }

  pointTimesSec.assign(points.size(), 0.0);
  for (size_t progressIndex = 0; progressIndex < progress.size(); ++progressIndex)
  {
    auto const & current = progress[progressIndex];
    if (progressIndex == 0)
    {
      pointTimesSec[current.m_pointIndex] = current.m_travelTimeSec;
      continue;
    }

    auto const & previous = progress[progressIndex - 1];
    if (current.m_pointIndex <= previous.m_pointIndex || current.m_travelTimeSec < previous.m_travelTimeSec)
      return false;

    double distanceM = 0.0;
    for (size_t pointIndex = previous.m_pointIndex + 1; pointIndex <= current.m_pointIndex; ++pointIndex)
      distanceM += mercator::DistanceOnEarth(points[pointIndex - 1], points[pointIndex]);

    double coveredM = 0.0;
    for (size_t pointIndex = previous.m_pointIndex + 1; pointIndex <= current.m_pointIndex; ++pointIndex)
    {
      coveredM += mercator::DistanceOnEarth(points[pointIndex - 1], points[pointIndex]);
      double const fraction = distanceM > 0.0
                                  ? coveredM / distanceM
                                  : static_cast<double>(pointIndex - previous.m_pointIndex) /
                                        static_cast<double>(current.m_pointIndex - previous.m_pointIndex);
      pointTimesSec[pointIndex] = previous.m_travelTimeSec +
                                  (current.m_travelTimeSec - previous.m_travelTimeSec) * fraction;
    }
  }
  return true;
}

bool ParseTomTomRoute(std::string_view response, std::vector<m2::PointD> & points,
                      std::vector<traffic::SpeedGroup> & speedGroups, std::vector<double> & pointTimesSec,
                      double & travelTimeSec)
{
  size_t summaryPos = response.find("\"summary\"");
  if (summaryPos == std::string_view::npos ||
      !ReadNumber(response, summaryPos, "\"travelTimeInSeconds\"", travelTimeSec))
  {
    return false;
  }

  size_t pointsPos = response.find("\"points\":[");
  if (pointsPos == std::string_view::npos)
    return false;
  pointsPos += std::string_view("\"points\":[").size();
  size_t const end = response.find(']', pointsPos);
  if (end == std::string_view::npos)
    return false;

  std::string_view const routePoints = response.substr(pointsPos, end - pointsPos);
  size_t pos = 0;
  while (routePoints.find("\"latitude\"", pos) != std::string_view::npos)
  {
    double lat = 0.0;
    double lon = 0.0;
    if (!ReadNumber(routePoints, pos, "\"latitude\"", lat) ||
        !ReadNumber(routePoints, pos, "\"longitude\"", lon))
    {
      return false;
    }
    points.push_back(mercator::FromLatLon(lat, lon));
  }
  if (points.size() < 2)
    return false;
  speedGroups.assign(points.size() - 1, traffic::SpeedGroup::G5);
  ParseTrafficSections(response, speedGroups);
  // Older or partially successful API responses can omit progress. Keep routing usable with the
  // previous fallback below rather than rejecting an otherwise valid route.
  ParseProgressTimes(response, points, pointTimesSec);
  return true;
}

struct TomTomRouteData
{
  std::vector<m2::PointD> m_points;
  std::vector<traffic::SpeedGroup> m_speedGroups;
  struct Maneuver
  {
    size_t m_pointIndex = 0;
    routing::turns::CarDirection m_direction = routing::turns::CarDirection::None;
    routing::RouteSegment::RoadNameInfo m_roadName;
  };
  std::vector<Maneuver> m_maneuvers;
  std::vector<double> m_pointTimesSec;
  double m_travelTimeSec = 0.0;
};

routing::turns::CarDirection ToCarDirection(std::string_view maneuver)
{
  using routing::turns::CarDirection;
  // TomTom's guidance also emits "STRAIGHT" and "FOLLOW" notices when the road name or
  // geometry changes.  Organic Maps' offline router does not turn those low-level notices
  // into separate header instructions, so keep the online route consistent: show the next
  // actionable maneuver (the curved left/right/U-turn/exit arrow) instead.
  if (maneuver == "KEEP_RIGHT" || maneuver == "BEAR_RIGHT") return CarDirection::TurnSlightRight;
  if (maneuver == "TURN_RIGHT") return CarDirection::TurnRight;
  if (maneuver == "SHARP_RIGHT") return CarDirection::TurnSharpRight;
  if (maneuver == "KEEP_LEFT" || maneuver == "BEAR_LEFT") return CarDirection::TurnSlightLeft;
  if (maneuver == "TURN_LEFT") return CarDirection::TurnLeft;
  if (maneuver == "SHARP_LEFT") return CarDirection::TurnSharpLeft;
  if (maneuver == "MAKE_UTURN" || maneuver == "TRY_MAKE_UTURN") return CarDirection::UTurnLeft;
  if (maneuver == "TAKE_EXIT" || maneuver == "MOTORWAY_EXIT_RIGHT") return CarDirection::ExitHighwayToRight;
  if (maneuver == "MOTORWAY_EXIT_LEFT") return CarDirection::ExitHighwayToLeft;
  if (maneuver == "ROUNDABOUT_CROSS" || maneuver == "ROUNDABOUT_RIGHT" || maneuver == "ROUNDABOUT_LEFT" ||
      maneuver == "ROUNDABOUT_BACK")
    return CarDirection::EnterRoundAbout;
  if (maneuver == "ARRIVE" || maneuver == "ARRIVE_LEFT" || maneuver == "ARRIVE_RIGHT")
    return CarDirection::ReachedYourDestination;
  return CarDirection::None;
}

routing::RouteSegment::RoadNameInfo MakeRoadNameInfo(std::string_view street, std::string_view roadNumber)
{
  routing::RouteSegment::RoadNameInfo roadName{std::string(street)};
  roadName.m_ref = std::string(roadNumber);

  // TomTom writes Tennessee state routes as, for example, "TN-102". Organic Maps' generic road
  // shield needs the visible number; the street name remains alongside it when TomTom supplies both.
  auto const isTennesseeRef = [](std::string_view value)
  {
    return value.starts_with("TN-") && value.size() > 3 &&
           std::all_of(value.begin() + 3, value.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
  };
  if (isTennesseeRef(roadNumber))
  {
    roadName.m_ref = std::string(roadNumber.substr(3));
  }
  else if (roadNumber.empty() && isTennesseeRef(street))
  {
    roadName.m_ref = std::string(street.substr(3));
    roadName.m_name.clear();
  }
  return roadName;
}

void ParseGuidanceInstructions(std::string_view response, std::vector<TomTomRouteData::Maneuver> & maneuvers)
{
  size_t pos = response.find("\"guidance\"");
  if (pos == std::string_view::npos || (pos = response.find("\"instructions\"", pos)) == std::string_view::npos)
    return;
  while (true)
  {
    size_t const pointPos = response.find("\"pointIndex\"", pos);
    if (pointPos == std::string_view::npos)
      return;
    size_t const nextPointPos = response.find("\"pointIndex\"", pointPos + 1);
    std::string_view const instruction = response.substr(pointPos, nextPointPos == std::string_view::npos
                                                                        ? std::string_view::npos
                                                                        : nextPointPos - pointPos);
    size_t instructionPos = 0;
    double pointIndex = 0.0;
    std::string_view maneuver;
    if (ReadNumber(instruction, instructionPos, "\"pointIndex\"", pointIndex) &&
        ReadString(instruction, instructionPos, "\"maneuver\"", maneuver))
    {
      auto const direction = ToCarDirection(maneuver);
      if (direction != routing::turns::CarDirection::None)
      {
        std::string_view street;
        std::string_view roadNumber;
        // TomTom commonly serializes "street" before "maneuver" in an instruction.  Search the
        // complete instruction instead of continuing from the maneuver parser's current position.
        size_t streetPos = 0;
        ReadString(instruction, streetPos, "\"street\"", street);
        ReadFirstStringInArray(instruction, "\"roadNumbers\"", roadNumber);
        TomTomRouteData::Maneuver turn;
        turn.m_pointIndex = static_cast<size_t>(std::max(0.0, pointIndex));
        turn.m_direction = direction;
        turn.m_roadName = MakeRoadNameInfo(street, roadNumber);
        maneuvers.push_back(std::move(turn));
      }
    }
    if (nextPointPos == std::string_view::npos)
      return;
    pos = nextPointPos;
  }
}

struct FlowSegmentData
{
  std::vector<m2::PointD> m_geometry;
  traffic::SpeedGroup m_speedGroup = traffic::SpeedGroup::G5;
};

struct CachedFlowSegment
{
  FlowSegmentData m_flow;
  int64_t m_expiresAtSeconds = 0;
};

std::mutex g_flowSegmentCacheMutex;
std::unordered_map<std::string, CachedFlowSegment> g_flowSegmentCache;

int64_t RouteFlowNowSeconds()
{
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string FlowCacheKey(m2::PointD const & point)
{
  // About eleven metres of precision is enough to reuse the same road answer without accidentally
  // treating roads on opposite sides of a wide junction as the same segment.
  auto const latLon = mercator::ToLatLon(point);
  return std::to_string(std::llround(latLon.m_lat * 10000.0)) + ":" +
         std::to_string(std::llround(latLon.m_lon * 10000.0));
}

bool GetCachedFlowSegment(m2::PointD const & point, FlowSegmentData & flow)
{
  std::lock_guard lock(g_flowSegmentCacheMutex);
  int64_t const now = RouteFlowNowSeconds();
  for (auto it = g_flowSegmentCache.begin(); it != g_flowSegmentCache.end();)
  {
    if (it->second.m_expiresAtSeconds <= now)
      it = g_flowSegmentCache.erase(it);
    else
      ++it;
  }
  auto const it = g_flowSegmentCache.find(FlowCacheKey(point));
  if (it == g_flowSegmentCache.end())
    return false;
  flow = it->second.m_flow;
  return true;
}

void CacheFlowSegment(m2::PointD const & point, FlowSegmentData const & flow)
{
  std::lock_guard lock(g_flowSegmentCacheMutex);
  // TomTom's public Flow service updates once per minute, so retaining a result for 60 seconds
  // cannot make repeat route searches less fresh while it can eliminate repeated API calls.
  g_flowSegmentCache[FlowCacheKey(point)] = {flow, RouteFlowNowSeconds() + 60};
}

traffic::SpeedGroup SpeedGroupForFlow(double currentSpeed, double freeFlowSpeed, bool roadClosure)
{
  if (roadClosure || freeFlowSpeed <= 0.0)
    return roadClosure ? traffic::SpeedGroup::G0 : traffic::SpeedGroup::G5;
  double const relativeSpeed = std::clamp(currentSpeed / freeFlowSpeed, 0.0, 1.0);
  // TomTom's relative0 Flow style uses these same live-speed boundaries.
  if (relativeSpeed < 0.15)
    return traffic::SpeedGroup::G0;
  if (relativeSpeed < 0.35)
    return traffic::SpeedGroup::G1;
  if (relativeSpeed < 0.75)
    return traffic::SpeedGroup::G3;
  return traffic::SpeedGroup::G5;
}

bool ParseFlowSegment(std::string_view response, FlowSegmentData & flow)
{
  size_t pos = response.find("\"flowSegmentData\"");
  if (pos == std::string_view::npos)
    return false;

  double currentSpeed = 0.0;
  double freeFlowSpeed = 0.0;
  bool roadClosure = false;
  if (!ReadNumber(response, pos, "\"currentSpeed\"", currentSpeed) ||
      !ReadNumber(response, pos, "\"freeFlowSpeed\"", freeFlowSpeed))
  {
    return false;
  }
  ReadBool(response, pos, "\"roadClosure\"", roadClosure);

  size_t coordinatesPos = response.find("\"coordinates\"", pos);
  if (coordinatesPos == std::string_view::npos)
    return false;
  size_t pointsPos = coordinatesPos;
  while (response.find("\"latitude\"", pointsPos) != std::string_view::npos)
  {
    double latitude = 0.0;
    double longitude = 0.0;
    if (!ReadNumber(response, pointsPos, "\"latitude\"", latitude) ||
        !ReadNumber(response, pointsPos, "\"longitude\"", longitude))
    {
      return false;
    }
    flow.m_geometry.push_back(mercator::FromLatLon(latitude, longitude));
  }
  if (flow.m_geometry.size() < 2)
    return false;
  flow.m_speedGroup = SpeedGroupForFlow(currentSpeed, freeFlowSpeed, roadClosure);
  return true;
}

std::string MakeFlowSegmentUrl(m2::PointD const & point, std::string const & apiKey)
{
  auto const latLon = mercator::ToLatLon(point);
  std::ostringstream url;
  url.precision(8);
  url << "https://api.tomtom.com/traffic/services/4/flowSegmentData/relative0/10/json?point=" << latLon.m_lat << ','
      << latLon.m_lon << "&key=" << apiKey;
  return url.str();
}

std::vector<size_t> SelectFlowSamples(std::vector<m2::PointD> const & points)
{
  std::vector<size_t> samples;
  if (points.size() < 2)
    return samples;
  samples.push_back(0);
  double distanceSinceLastSampleM = 0.0;
  for (size_t i = 1; i < points.size() && samples.size() < kMaxFlowSamplesPerRoute; ++i)
  {
    distanceSinceLastSampleM += mercator::DistanceOnEarth(points[i - 1], points[i]);
    if (distanceSinceLastSampleM >= kFlowSampleSpacingM)
    {
      samples.push_back(i);
      distanceSinceLastSampleM = 0.0;
    }
  }
  return samples;
}

void ApplyFlowSegment(FlowSegmentData const & flow, size_t sampleIndex, std::vector<m2::PointD> const & routePoints,
                      std::vector<traffic::SpeedGroup> & speedGroups)
{
  double segmentLengthM = 0.0;
  for (size_t i = 1; i < flow.m_geometry.size(); ++i)
    segmentLengthM += mercator::DistanceOnEarth(flow.m_geometry[i - 1], flow.m_geometry[i]);

  // The service returns the matched road's shape. Apply its live speed over the comparable route
  // length centered at the sampled route point; a later sample supersedes an earlier overlap.
  double const halfCoverageM = std::max(100.0, segmentLengthM * 0.5);
  size_t first = sampleIndex;
  double coveredM = 0.0;
  while (first > 0 && coveredM < halfCoverageM)
  {
    coveredM += mercator::DistanceOnEarth(routePoints[first - 1], routePoints[first]);
    --first;
  }
  size_t last = sampleIndex;
  coveredM = 0.0;
  while (last + 1 < routePoints.size() && coveredM < halfCoverageM)
  {
    coveredM += mercator::DistanceOnEarth(routePoints[last], routePoints[last + 1]);
    ++last;
  }
  for (size_t i = first; i < last && i < speedGroups.size(); ++i)
    speedGroups[i] = flow.m_speedGroup;
}

void ApplyLiveFlow(std::vector<m2::PointD> const & points, std::vector<traffic::SpeedGroup> & speedGroups,
                   std::vector<std::string> const & keys, size_t & flowKeyIndex,
                   routing::RouterDelegate const & delegate)
{
  for (size_t const sampleIndex : SelectFlowSamples(points))
  {
    if (delegate.IsCancelled())
      return;
    FlowSegmentData flow;
    if (GetCachedFlowSegment(points[sampleIndex], flow))
    {
      ApplyFlowSegment(flow, sampleIndex, points, speedGroups);
      continue;
    }
    if (!ReserveNonTileRequest(true /* flowSegment */))
      return;
    platform::HttpClient request(MakeFlowSegmentUrl(points[sampleIndex], keys[flowKeyIndex]));
    request.SetTimeout(kFlowSegmentRequestTimeoutSec);
    request.RunHttpRequest();
    if (delegate.IsCancelled())
      return;
    if (request.ErrorCode() == 429 && keys.size() > 1)
    {
      flowKeyIndex = (flowKeyIndex + 1) % keys.size();
      LOG(LINFO, ("TomTomRouter: flow key exhausted (429), rotating to index", flowKeyIndex));
      continue;
    }
    if (request.ErrorCode() != 200)
      continue;
    if (ParseFlowSegment(request.ServerResponse(), flow))
    {
      CacheFlowSegment(points[sampleIndex], flow);
      ApplyFlowSegment(flow, sampleIndex, points, speedGroups);
    }
  }
}

bool ParseTomTomRoutes(std::string_view response, std::vector<TomTomRouteData> & routes)
{
  size_t pos = response.find("\"routes\"");
  if (pos == std::string_view::npos)
    return false;
  pos = response.find('[', pos);
  if (pos == std::string_view::npos)
    return false;
  ++pos;

  while (pos < response.size())
  {
    while (pos < response.size() && (response[pos] == ' ' || response[pos] == '\t' || response[pos] == '\n' ||
                                     response[pos] == ','))
      ++pos;
    if (pos == response.size() || response[pos] == ']')
      break;

    std::string_view routeJson;
    if (!ExtractJsonObject(response, pos, routeJson))
      return false;

    TomTomRouteData route;
    if (!ParseTomTomRoute(routeJson, route.m_points, route.m_speedGroups, route.m_pointTimesSec,
                          route.m_travelTimeSec))
      return false;
    ParseGuidanceInstructions(routeJson, route.m_maneuvers);
    routes.push_back(std::move(route));
  }
  return !routes.empty();
}

std::string MakeRouteUrl(routing::Checkpoints const & checkpoints, std::string const & apiKey)
{
  std::ostringstream url;
  url.precision(8);
  url << "https://api.tomtom.com/routing/1/calculateRoute/";
  bool first = true;
  for (auto const & point : checkpoints.GetPoints())
  {
    if (!first)
      url << ':';
    first = false;
    auto const latLon = mercator::ToLatLon(point);
    url << latLon.m_lat << ',' << latLon.m_lon;
  }
  // Ask for the fastest route plus up to two meaningfully different choices. TomTom may return
  // fewer when no useful alternative exists. Progress supplies cumulative travel times along the
  // geometry for an accurate ETA without an additional API request.
  url << "/json?traffic=true&sectionType=traffic&routeType=fastest&travelMode=car"
         "&instructionsType=text&language=en-US&extendedRouteRepresentation=travelTime"
         "&maxAlternatives=2&alternativeType=anyRoute&key="
      << apiKey;
  return url.str();
}

routing::Route MakeRoute(std::vector<m2::PointD> const & points,
                          std::vector<traffic::SpeedGroup> const & speedGroups,
                          std::vector<TomTomRouteData::Maneuver> const & maneuvers,
                          std::vector<double> const & pointTimesSec, double travelTimeSec)
{
  using namespace routing;

  // Organic Maps routes contain one zero-length segment at the beginning: geometry[0] and
  // geometry[1] are the same point, and RouteSegment 0 ends at geometry[1].  FillSegmentInfo(),
  // route following, and the on-map maneuver-arrow renderer all rely on that convention.  Keep
  // TomTom point indices separate below, then shift them by one when constructing OM turn indices.
  std::vector<m2::PointD> routePoints;
  routePoints.reserve(points.size() + 1);
  routePoints.push_back(points.front());
  routePoints.insert(routePoints.end(), points.begin(), points.end());

  Route route;
  std::vector<RouteSegment> segments;
  std::vector<double> times;
  segments.reserve(points.size());
  times.reserve(points.size());

  Segment const fakeSegment(kFakeNumMwmId, 0, 0, true /* forward */);
  // A RouteSegment represents the road ending at its junction.  Keep the street returned by a
  // TomTom "turn onto <street>" instruction on every following piece of that road.  The standard
  // Organic Maps navigation header asks for the first road name after a turn, and this makes that
  // lookup reliable even when TomTom's geometry has many very short pieces.
  size_t nextManeuver = 0;
  RouteSegment::RoadNameInfo currentRoadName;
  for (size_t routePointIndex = 1; routePointIndex < routePoints.size(); ++routePointIndex)
  {
    size_t const tomTomPointIndex = routePointIndex - 1;
    turns::TurnItem turn(routePointIndex, turns::CarDirection::None);
    while (nextManeuver < maneuvers.size() && maneuvers[nextManeuver].m_pointIndex < tomTomPointIndex)
    {
      if (!maneuvers[nextManeuver].m_roadName.empty())
        currentRoadName = maneuvers[nextManeuver].m_roadName;
      ++nextManeuver;
    }
    if (nextManeuver < maneuvers.size() && maneuvers[nextManeuver].m_pointIndex == tomTomPointIndex)
      turn = turns::TurnItem(routePointIndex, maneuvers[nextManeuver].m_direction);
    if (routePointIndex + 1 == routePoints.size())
      turn = turns::TurnItem(routePointIndex, turns::CarDirection::ReachedYourDestination);

    auto const junction = geometry::PointWithAltitude(routePoints[routePointIndex], 0.0);
    segments.emplace_back(fakeSegment, turn, junction, currentRoadName);
    if (routePointIndex == 1)
    {
      segments.back().SetTraffic(speedGroups.front());
      times.push_back(0.0);
    }
    else
    {
      size_t const tomTomSegmentIndex = routePointIndex - 2;
      segments.back().SetTraffic(speedGroups[tomTomSegmentIndex]);
      // Progress contains cumulative travel times at route geometry points. If the API did not
      // provide it, retain the old even split as a safe compatibility fallback.
      if (pointTimesSec.size() == points.size())
        times.push_back(pointTimesSec[tomTomPointIndex]);
      else
        times.push_back(travelTimeSec * static_cast<double>(tomTomSegmentIndex + 1) /
                        static_cast<double>(speedGroups.size()));
    }
  }
  FillSegmentInfo(times, segments);
  route.SetRouteSegments(std::move(segments));

  std::vector<Route::SubrouteAttrs> subroutes;
  subroutes.emplace_back(geometry::PointWithAltitude(routePoints.front(), 0.0),
                          geometry::PointWithAltitude(routePoints.back(), 0.0), 0, routePoints.size() - 1);
  route.SetSubroutes(std::move(subroutes));
  route.SetGeometry(routePoints.begin(), routePoints.end());
  return route;
}
}  // namespace

TomTomRouter::TomTomRouter(std::vector<std::string> keys) : m_keys(std::move(keys)) {}

routing::RouterResultCode TomTomRouter::CalculateRoute(routing::Checkpoints const & checkpoints, m2::PointD const &,
                                                        bool, routing::RouterDelegate const & delegate,
                                                        routing::RoutesResult & result)
{
  if (delegate.IsCancelled() || m_keys.empty() || checkpoints.GetPoints().size() != 2)
    return routing::RouterResultCode::Cancelled;

  if (!ReserveNonTileRequest(false /* flowSegment */))
  {
    LOG(LWARNING, ("TomTomRouter: daily non-tile safety budget exhausted"));
    return routing::RouterResultCode::RouteNotFound;
  }

  delegate.OnProgress(5.0f);
  std::string response;
  size_t const startRoutingIndex = m_routingKeyIndex;
  for (;;)
  {
    platform::HttpClient request(MakeRouteUrl(checkpoints, m_keys[m_routingKeyIndex]));
    request.SetTimeout(kRouteRequestTimeoutSec);
    request.RunHttpRequest();
    if (delegate.IsCancelled())
      return routing::RouterResultCode::Cancelled;
    if (request.ErrorCode() == 429 && m_keys.size() > 1)
    {
      m_routingKeyIndex = (m_routingKeyIndex + 1) % m_keys.size();
      LOG(LINFO, ("TomTomRouter: routing key exhausted (429), rotating to index", m_routingKeyIndex));
      if (m_routingKeyIndex == startRoutingIndex)
        return routing::RouterResultCode::RouteNotFound;
      continue;
    }
    if (request.ErrorCode() != 200)
      return routing::RouterResultCode::RouteNotFound;
    response = request.ServerResponse();
    break;
  }

  std::vector<TomTomRouteData> routes;
  if (!ParseTomTomRoutes(response, routes))
  {
    LOG(LWARNING, ("TomTomRouter: route response could not be decoded"));
    return routing::RouterResultCode::RouteNotFound;
  }

  for (size_t routeIndex = 0; routeIndex < routes.size(); ++routeIndex)
  {
    auto const & routeData = routes[routeIndex];
    auto speedGroups = routeData.m_speedGroups;
    // The first route is selected when the preview opens. Do not spend Flow calls on alternatives
    // the driver may never choose; their incident data remains available without extra requests.
    if (routeIndex == 0)
      ApplyLiveFlow(routeData.m_points, speedGroups, m_keys, m_flowKeyIndex, delegate);
    auto route = MakeRoute(routeData.m_points, speedGroups, routeData.m_maneuvers, routeData.m_pointTimesSec,
                           routeData.m_travelTimeSec);
    if (result.m_routes.empty())
      result.MakeFrom("TomTomTraffic", std::move(route));
    else
      result.m_routes.emplace_back(std::move(static_cast<routing::RouteBase &>(route)));
  }
  delegate.OnProgress(100.0f);
  return routing::RouterResultCode::NoError;
}
