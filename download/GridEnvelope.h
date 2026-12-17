// ======================================================================
/*!
 * \brief The longitude-latitude envelope of grid data
 */
// ======================================================================

#pragma once

#include <optional>

class NFmiArea;

namespace SmartMet
{
namespace GRIB2
{
class GridDefinition;
}

namespace Plugin
{
namespace Download
{
// The envelope of the longitudes and the latitudes of the points of a grid. The west edge is in
// the range [-180,180) and the longitudes grow eastwards from it: the east edge is greater than
// 180 for a grid across the antimeridian. A grid around a pole covers all the longitudes.

struct LonLatEnvelope
{
  double west = 0;
  double south = 0;
  double east = 0;
  double north = 0;
};

// The envelope of a projected or a rotated latlon grid. Nothing is returned for a latlon grid,
// whose corners are its envelope, and for a grid whose edges cannot be followed.

std::optional<LonLatEnvelope> gridEnvelope(const GRIB2::GridDefinition& grid);

// Is the pole of the given latitude inside the area of querydata? The edges of a grid around a
// pole do not reach the pole, where all the longitudes meet.

bool poleInArea(const NFmiArea& area, double latitude);

}  // namespace Download
}  // namespace Plugin
}  // namespace SmartMet
