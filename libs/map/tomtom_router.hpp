#pragma once

#include "routing/router.hpp"

#include <string>
#include <vector>

// Online, traffic-aware car router used by this private build. Organic Maps still renders and
// follows the resulting route; TomTom supplies the live-traffic geometry and travel time.
class TomTomRouter final : public routing::IRouter
{
public:
  explicit TomTomRouter(std::vector<std::string> keys);

  std::string GetName() const override { return "TomTomTraffic"; }
  void ClearState() override {}
  void SetGuides(routing::GuidesTracks &&) override {}
  routing::RouterResultCode CalculateRoute(routing::Checkpoints const & checkpoints,
                                           m2::PointD const & startDirection, bool adjust,
                                           routing::RouterDelegate const & delegate,
                                           routing::RoutesResult & result) override;
  bool FindClosestProjectionToRoad(m2::PointD const &, m2::PointD const &, double,
                                   routing::EdgeProj &) override
  {
    return false;
  }

private:
  std::vector<std::string> m_keys;
  size_t m_routingKeyIndex = 0;
  size_t m_flowKeyIndex = 0;
};
