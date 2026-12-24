#include "map/tomtom_traffic_tile_provider.hpp"

#include "platform/http_client.hpp"
#include "platform/settings.hpp"

#include "base/assert.hpp"
#include "base/logging.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <iterator>
#include <limits>
#include <optional>
#include <sstream>
#include <string_view>

namespace
{
double constexpr kTomTomTrafficRequestTimeoutSec = 10.0;
std::string_view constexpr kDailyDateKey = "TomTomTrafficTileDate";
std::string_view constexpr kDailyCountKey = "TomTomTrafficTileCount";

int64_t NowSeconds()
{
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string TodayUtc()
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

bool ReadVarint(std::string_view data, size_t & pos, uint64_t & value)
{
  value = 0;
  for (uint32_t shift = 0; shift < 64; shift += 7)
  {
    if (pos >= data.size())
      return false;
    uint8_t const byte = static_cast<uint8_t>(data[pos++]);
    value |= static_cast<uint64_t>(byte & 0x7f) << shift;
    if ((byte & 0x80) == 0)
      return true;
  }
  return false;
}

bool ReadLengthDelimited(std::string_view data, size_t & pos, std::string_view & value)
{
  uint64_t size = 0;
  if (!ReadVarint(data, pos, size) || size > data.size() - pos)
    return false;
  value = data.substr(pos, static_cast<size_t>(size));
  pos += static_cast<size_t>(size);
  return true;
}

bool SkipField(std::string_view data, size_t & pos, uint32_t wireType)
{
  uint64_t ignored = 0;
  switch (wireType)
  {
  case 0: return ReadVarint(data, pos, ignored);
  case 1:
    if (data.size() - pos < 8)
      return false;
    pos += 8;
    return true;
  case 2:
  {
    std::string_view ignoredBytes;
    return ReadLengthDelimited(data, pos, ignoredBytes);
  }
  case 5:
    if (data.size() - pos < 4)
      return false;
    pos += 4;
    return true;
  default: return false;
  }
}

bool ReadPackedVarints(std::string_view data, size_t & pos, std::vector<uint32_t> & values)
{
  std::string_view packed;
  if (!ReadLengthDelimited(data, pos, packed))
    return false;
  size_t packedPos = 0;
  while (packedPos < packed.size())
  {
    uint64_t value = 0;
    if (!ReadVarint(packed, packedPos, value) || value > std::numeric_limits<uint32_t>::max())
      return false;
    values.push_back(static_cast<uint32_t>(value));
  }
  return true;
}

int64_t ZigZagDecode(uint32_t value)
{
  return static_cast<int64_t>(value >> 1) ^ -static_cast<int64_t>(value & 1);
}

struct VectorFeature
{
  std::vector<uint32_t> m_tags;
  std::vector<uint32_t> m_geometry;
  uint32_t m_type = 0;
};

struct VectorValue
{
  std::optional<double> m_number;
  std::optional<std::string> m_string;
  std::optional<bool> m_bool;
};

bool ParseVectorFeature(std::string_view data, VectorFeature & feature)
{
  size_t pos = 0;
  while (pos < data.size())
  {
    uint64_t key = 0;
    if (!ReadVarint(data, pos, key))
      return false;
    uint32_t const field = static_cast<uint32_t>(key >> 3);
    uint32_t const wire = static_cast<uint32_t>(key & 7);
    if (field == 2 && wire == 2)
    {
      if (!ReadPackedVarints(data, pos, feature.m_tags))
        return false;
    }
    else if (field == 3 && wire == 0)
    {
      uint64_t value = 0;
      if (!ReadVarint(data, pos, value))
        return false;
      feature.m_type = static_cast<uint32_t>(value);
    }
    else if (field == 4 && wire == 2)
    {
      if (!ReadPackedVarints(data, pos, feature.m_geometry))
        return false;
    }
    else if (!SkipField(data, pos, wire))
    {
      return false;
    }
  }
  return true;
}

bool ParseVectorValue(std::string_view data, VectorValue & value)
{
  size_t pos = 0;
  while (pos < data.size())
  {
    uint64_t key = 0;
    if (!ReadVarint(data, pos, key))
      return false;
    uint32_t const field = static_cast<uint32_t>(key >> 3);
    uint32_t const wire = static_cast<uint32_t>(key & 7);
    if (field == 1 && wire == 2)
    {
      std::string_view string;
      if (!ReadLengthDelimited(data, pos, string))
        return false;
      value.m_string.emplace(string);
    }
    else if (field == 2 && wire == 5)
    {
      if (data.size() - pos < 4)
        return false;
      float number = 0.0f;
      std::memcpy(&number, data.data() + pos, sizeof(number));
      pos += 4;
      value.m_number = number;
    }
    else if (field == 3 && wire == 1)
    {
      if (data.size() - pos < 8)
        return false;
      double number = 0.0;
      std::memcpy(&number, data.data() + pos, sizeof(number));
      pos += 8;
      value.m_number = number;
    }
    else if (field >= 4 && field <= 7 && wire == 0)
    {
      uint64_t number = 0;
      if (!ReadVarint(data, pos, number))
        return false;
      if (field == 7)
        value.m_bool = number != 0;
      else
        value.m_number = field == 6 ? static_cast<double>(ZigZagDecode(static_cast<uint32_t>(number)))
                                    : static_cast<double>(number);
    }
    else if (!SkipField(data, pos, wire))
    {
      return false;
    }
  }
  return true;
}

std::vector<TomTomTrafficLine> DecodeGeometry(VectorFeature const & feature, double trafficLevel,
                                              std::string const & roadType, bool oneSide, bool leftHandTraffic,
                                              uint32_t extent, df::TileKey const & tileKey)
{
  std::vector<TomTomTrafficLine> lines;
  if (feature.m_type != 2 || extent == 0)
    return lines;

  auto const tileRect = tileKey.GetGlobalRect();
  int64_t x = 0;
  int64_t y = 0;
  std::vector<m2::PointD> currentLine;
  auto const flushLine = [&]
  {
    if (currentLine.size() > 1)
      lines.push_back({std::move(currentLine), trafficLevel, roadType, oneSide, leftHandTraffic});
    currentLine.clear();
  };
  auto const point = [&tileRect, extent](int64_t px, int64_t py)
  {
    double const xRatio = static_cast<double>(px) / extent;
    double const yRatio = static_cast<double>(py) / extent;
    return m2::PointD(tileRect.minX() + xRatio * tileRect.SizeX(),
                      tileRect.maxY() - yRatio * tileRect.SizeY());
  };

  size_t pos = 0;
  while (pos < feature.m_geometry.size())
  {
    uint32_t const commandAndCount = feature.m_geometry[pos++];
    uint32_t const command = commandAndCount & 7;
    uint32_t const count = commandAndCount >> 3;
    if (command != 1 && command != 2 && command != 7)
      return {};
    if ((command == 1 || command == 2) && feature.m_geometry.size() - pos < static_cast<size_t>(count) * 2)
      return {};
    for (uint32_t i = 0; i < count; ++i)
    {
      if (command == 7)
        break;
      x += ZigZagDecode(feature.m_geometry[pos++]);
      y += ZigZagDecode(feature.m_geometry[pos++]);
      if (command == 1)
      {
        flushLine();
        currentLine.push_back(point(x, y));
      }
      else
      {
        currentLine.push_back(point(x, y));
      }
    }
  }
  flushLine();
  return lines;
}

bool ParseTrafficVectorTile(std::string_view data, df::TileKey const & tileKey, std::vector<TomTomTrafficLine> & lines)
{
  size_t pos = 0;
  while (pos < data.size())
  {
    uint64_t key = 0;
    if (!ReadVarint(data, pos, key))
      return false;
    uint32_t const field = static_cast<uint32_t>(key >> 3);
    uint32_t const wire = static_cast<uint32_t>(key & 7);
    if (field != 3 || wire != 2)
    {
      if (!SkipField(data, pos, wire))
        return false;
      continue;
    }

    std::string_view layerData;
    if (!ReadLengthDelimited(data, pos, layerData))
      return false;
    std::string name;
    std::vector<std::string> keys;
    std::vector<VectorValue> values;
    std::vector<VectorFeature> features;
    uint32_t extent = 4096;
    size_t layerPos = 0;
    while (layerPos < layerData.size())
    {
      uint64_t layerKey = 0;
      if (!ReadVarint(layerData, layerPos, layerKey))
        return false;
      uint32_t const layerField = static_cast<uint32_t>(layerKey >> 3);
      uint32_t const layerWire = static_cast<uint32_t>(layerKey & 7);
      if (layerField == 1 && layerWire == 2)
      {
        std::string_view value;
        if (!ReadLengthDelimited(layerData, layerPos, value))
          return false;
        name.assign(value);
      }
      else if (layerField == 2 && layerWire == 2)
      {
        std::string_view value;
        VectorFeature feature;
        if (!ReadLengthDelimited(layerData, layerPos, value) || !ParseVectorFeature(value, feature))
          return false;
        features.push_back(std::move(feature));
      }
      else if (layerField == 3 && layerWire == 2)
      {
        std::string_view value;
        if (!ReadLengthDelimited(layerData, layerPos, value))
          return false;
        keys.emplace_back(value);
      }
      else if (layerField == 4 && layerWire == 2)
      {
        std::string_view value;
        VectorValue vectorValue;
        if (!ReadLengthDelimited(layerData, layerPos, value) || !ParseVectorValue(value, vectorValue))
          return false;
        values.push_back(std::move(vectorValue));
      }
      else if (layerField == 5 && layerWire == 0)
      {
        uint64_t value = 0;
        if (!ReadVarint(layerData, layerPos, value))
          return false;
        extent = static_cast<uint32_t>(value);
      }
      else if (!SkipField(layerData, layerPos, layerWire))
      {
        return false;
      }
    }

    if (name != "Traffic flow")
    {
      LOG(LDEBUG, ("TomTomTile: skipping layer", name));
      continue;
    }
    LOG(LINFO, ("TomTomTile: layer 'Traffic flow' found, features:", features.size(),
                "tile:", tileKey.m_x, tileKey.m_y, tileKey.m_zoomLevel));
    for (auto const & feature : features)
    {
      double trafficLevel = 1.0;
      std::string roadType;
      bool oneSide = false;
      bool leftHandTraffic = false;
      for (size_t tag = 0; tag + 1 < feature.m_tags.size(); tag += 2)
      {
        uint32_t const keyIndex = feature.m_tags[tag];
        uint32_t const valueIndex = feature.m_tags[tag + 1];
        if (keyIndex >= keys.size() || valueIndex >= values.size())
          continue;

        std::string const & keyName = keys[keyIndex];
        VectorValue const & value = values[valueIndex];
        if (keyName == "traffic_level" && value.m_number.has_value())
        {
          trafficLevel = *value.m_number;
        }
        else if (keyName == "road_type" && value.m_string.has_value())
        {
          roadType = *value.m_string;
        }
        else if (keyName == "traffic_road_coverage" && value.m_string.has_value())
        {
          oneSide = *value.m_string == "one_side";
        }
        else if (keyName == "left_hand_traffic" && value.m_bool.value_or(false))
        {
          leftHandTraffic = true;
        }
      }
      auto featureLines = DecodeGeometry(feature, trafficLevel, roadType, oneSide, leftHandTraffic, extent, tileKey);
      lines.insert(lines.end(), std::make_move_iterator(featureLines.begin()), std::make_move_iterator(featureLines.end()));
    }
  }
  return true;
}

int ToWebX(df::TileKey const & key)
{
  int const z = static_cast<int>(key.m_zoomLevel) - 1;
  int const n = 1 << z;
  return ((key.m_x + n / 2) % n + n) % n;
}

int ToWebY(df::TileKey const & key)
{
  int const z = static_cast<int>(key.m_zoomLevel) - 1;
  int const n = 1 << z;
  return n / 2 - 1 - key.m_y;
}

}  // namespace

TomTomTrafficTileProvider::TomTomTrafficTileProvider(TVectorReadyFn onVectorReady)
  : m_onVectorReady(std::move(onVectorReady))
{
  CHECK(m_onVectorReady != nullptr, ());
}

void TomTomTrafficTileProvider::SetApiKeys(std::vector<std::string> keys)
{
  std::lock_guard lock(m_mutex);
  m_apiKeys.clear();
  for (auto & k : keys)
    if (!k.empty())
      m_apiKeys.push_back(std::move(k));
  m_activeKeyIndex = 0;
}

void TomTomTrafficTileProvider::RotateKey()
{
  std::lock_guard lock(m_mutex);
  if (m_apiKeys.size() > 1)
  {
    m_activeKeyIndex = (m_activeKeyIndex + 1) % m_apiKeys.size();
    LOG(LINFO, ("TomTomTrafficTileProvider: key exhausted (429), rotating to index", m_activeKeyIndex));
  }
}

bool TomTomTrafficTileProvider::HasApiKey() const
{
  std::lock_guard lock(m_mutex);
  return !m_apiKeys.empty();
}


bool TomTomTrafficTileProvider::ReserveRequestLocked(bool forRoute)
{
  int64_t const now = NowSeconds();
  // Spread map-panning requests out to avoid a burst when the user starts scrolling. Route tiles
  // bypass this gate so the full route corridor loads concurrently; the per-minute cap below still
  // applies to both paths.
  if (!forRoute && m_lastRequestSeconds != 0 && now - m_lastRequestSeconds < 1)
    return false;
  if (now - m_batchStartSeconds >= 60)
  {
    m_batchStartSeconds = now;
    m_batchCount = 0;
  }
  if (m_batchCount >= kMaxTilesPerBatch)
    return false;

  std::string const today = TodayUtc();
  std::string savedDate;
  uint32_t savedCount = 0;
  settings::TryGet(kDailyDateKey, savedDate);
  settings::TryGet(kDailyCountKey, savedCount);
  if (savedDate != today)
    savedCount = 0;
  if (savedCount >= kMaxTilesPerDay * m_apiKeys.size())
    return false;

  // Reserve before the HTTP attempt: a timeout, 404, or process crash still cannot cause an overage.
  settings::Set(kDailyDateKey, today);
  settings::Set(kDailyCountKey, savedCount + 1);
  m_lastRequestSeconds = now;
  ++m_batchCount;
  return true;
}

bool TomTomTrafficTileProvider::RequestTile(df::TileKey const & tileKey, dp::BackgroundMode mode, bool forRoute)
{
  int const z = static_cast<int>(tileKey.m_zoomLevel) - 1;
  if (z < 0 || z > 22)
    return false;
  int const y = ToWebY(tileKey);
  int const n = 1 << z;
  if (y < 0 || y >= n)
    return false;

  std::string apiKey;
  {
    std::lock_guard lock(m_mutex);
    if (m_apiKeys.empty() || !m_active.insert(tileKey).second)
      return !m_apiKeys.empty();
    if (!ReserveRequestLocked(forRoute))
    {
      m_active.erase(tileKey);
      return false;
    }
    apiKey = m_apiKeys[m_activeKeyIndex];
  }

  int const x = ToWebX(tileKey);
  // A new identifier each minute lets the renderer upload an updated image beside the old one and
  // atomically swap it in when ready instead of briefly clearing the traffic layer.
  std::string const uid = "tomtom-flow-relative/" + std::to_string(NowSeconds() / 60) + "/" + std::to_string(z) + "/" +
                          std::to_string(x) + "/" + std::to_string(y);
  // Vector tile (PBF/MVT) for the relative flow style: all roads colored relative to their
  // free-flow speed. Parsed by ParseTrafficVectorTile() and forwarded to the vector ready callback.
  std::string const url = "https://api.tomtom.com/traffic/map/4/tile/flow/relative/" + std::to_string(z) + "/" +
                          std::to_string(x) + "/" + std::to_string(y) + ".pbf?key=" + apiKey;

  platform::HttpClient request(url);
  request.SetTimeout(kTomTomTrafficRequestTimeoutSec);
  request.SetFollowRedirects(true);
  request.RunHttpRequestAsync([this, tileKey, uid](platform::HttpClient::Result result)
  {
    if (!result.m_success || result.m_errorCode != 200 || result.m_serverResponse.empty())
    {
      if (result.m_errorCode == 429)
        RotateKey();
      DropActive(tileKey);
      return;
    }

    std::vector<TomTomTrafficLine> lines;
    if (!ParseTrafficVectorTile(result.m_serverResponse, tileKey, lines))
    {
      LOG(LWARNING, ("TomTomTrafficTileProvider: cannot parse relative vector tile", uid));
      DropActive(tileKey);
      return;
    }

    if (DropActive(tileKey))
      m_onVectorReady(tileKey, std::move(lines));
  });
  return true;
}

void TomTomTrafficTileProvider::CancelTile(df::TileKey const & tileKey, dp::BackgroundMode)
{
  DropActive(tileKey);
}

bool TomTomTrafficTileProvider::IsActive(df::TileKey const & tileKey) const
{
  std::lock_guard lock(m_mutex);
  return m_active.count(tileKey) != 0;
}

bool TomTomTrafficTileProvider::DropActive(df::TileKey const & tileKey)
{
  std::lock_guard lock(m_mutex);
  return m_active.erase(tileKey) != 0;
}
