// ======================================================================
/*!
 * \brief OGC API Coverages request handler implementation
 *
 *        Metadata endpoints return JSON conforming to OGC API Common.
 *        The /coverage endpoint translates OGC parameters to the
 *        download plugin's ReqParams via request parameter mapping
 *        and delegates to the shared createStreamer() factory.
 */
// ======================================================================

#include "coverages/Handler.h"
#include "../Config.h"
#include "../DataStreamer.h"
#include "../Datum.h"
#include "../GridEnvelope.h"
#include "../Tools.h"
#include "ParamConfig.h"
#include "Query.h"
#include "StreamerFactory.h"
#include "coverages/ApiDefinition.h"
#include <boost/algorithm/string.hpp>
#include <boost/lexical_cast.hpp>
#include <engines/grid/Engine.h>
#include <engines/grid/MetaData.h>
#include <engines/querydata/Engine.h>
#include <engines/querydata/Envelope.h>
#include <engines/querydata/MetaData.h>
#include <engines/querydata/MetaQueryOptions.h>
#include <fmt/format.h>
#include <gis/ProjInfo.h>
#include <grid-files/common/Coordinate.h>
#include <grid-files/grib2/GridDefinition.h>
#include <grid-files/grid/Typedefs.h>
#include <grid-files/identification/GridDef.h>
#include <json/version.h>
#include <macgyver/Cancellation.h>
#include <macgyver/CharsetTools.h>
#include <engines/geonames/Engine.h>
#include <macgyver/DateTime.h>
#include <macgyver/Exception.h>
#include <macgyver/StringConversion.h>
#include <macgyver/TimeFormatter.h>
#include <macgyver/TimeParser.h>
#include <newbase/NFmiParam.h>
#include <newbase/NFmiString.h>
#include <spine/Convenience.h>
#include <spine/FmiApiKey.h>
#include <spine/HTTP.h>
#include <spine/HostInfo.h>
#include <timeseries/TimeSeriesGeneratorOptions.h>
#include <algorithm>
#include <cmath>
#include <cpl_error.h>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <list>
#include <memory>
#include <ogr_spatialref.h>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace SmartMet::Engine::Geonames
{
class Engine;
}  // namespace SmartMet::Engine::Geonames
namespace SmartMet::Spine
{
class Reactor;
}  // namespace SmartMet::Spine

using namespace std;

namespace SmartMet
{
namespace Plugin
{
namespace Download
{
// ----------------------------------------------------------------------
/*!
 * \brief Split a URL path into segments
 */
// ----------------------------------------------------------------------

namespace
{
vector<string> splitPath(const string &resource)
{
  vector<string> parts;
  boost::split(parts, resource, boost::is_any_of("/"));

  // Remove empty segments (leading slash produces one)
  parts.erase(
      std::remove_if(parts.begin(), parts.end(), [](const string &s) { return s.empty(); }),
      parts.end());

  return parts;
}
}  // namespace

// The root of the OGC API - Coverages resources
static const string COVERAGES_ROOT = "/coverages";

// ----------------------------------------------------------------------
/*!
 * \brief Set a JSON response
 */
// ----------------------------------------------------------------------

namespace
{
#if JSONCPP_VERSION_HEXA < 0x01090300
// jsoncpp before 1.9.3 (RHEL8) has no emitUTF8 and writes characters outside ASCII as \uXXXX:
// they are written as UTF-8 again, so that the responses are the same on every platform.
// Control characters stay escaped.
std::string unescapeUnicode(const std::string &json)
{
  std::string out;
  out.reserve(json.size());
  const auto hex = [&json](std::size_t pos) { return std::stoul(json.substr(pos, 4), nullptr, 16); };
  for (std::size_t i = 0; i < json.size(); i++)
  {
    if (json[i] != '\\' || i + 1 >= json.size())
    {
      out += json[i];
      continue;
    }
    if (json[i + 1] != 'u' || i + 5 >= json.size())
    {
      // An escape of another character, such as \\ or \"
      out += json[i];
      out += json[++i];
      continue;
    }
    unsigned long cp = hex(i + 2);
    std::size_t length = 6;
    if (cp >= 0xD800 && cp < 0xDC00 && i + 11 < json.size() && json[i + 6] == '\\' &&
        json[i + 7] == 'u')
    {
      cp = 0x10000 + ((cp - 0xD800) << 10) + (hex(i + 8) - 0xDC00);
      length = 12;
    }
    if (cp < 0x80)
    {
      out.append(json, i, length);
    }
    else if (cp < 0x800)
    {
      out += static_cast<char>(0xC0 | (cp >> 6));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else if (cp < 0x10000)
    {
      out += static_cast<char>(0xE0 | (cp >> 12));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else
    {
      out += static_cast<char>(0xF0 | (cp >> 18));
      out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    i += length - 1;
  }
  return out;
}
#endif

void setJsonResponse(Spine::HTTP::Response &theResponse, const Json::Value &doc)
{
  Json::StreamWriterBuilder builder;
  builder["indentation"] = "  ";
  builder["emitUTF8"] = true;
#if JSONCPP_VERSION_HEXA < 0x01090300
  theResponse.setContent(unescapeUnicode(Json::writeString(builder, doc)) + "\n");
#else
  theResponse.setContent(Json::writeString(builder, doc) + "\n");
#endif
  theResponse.setStatus(Spine::HTTP::Status::ok);
  theResponse.setHeader("Content-Type", "application/json");
  theResponse.setHeader("Access-Control-Allow-Origin", "*");
}

// ----------------------------------------------------------------------
/*!
 * \brief Set an RFC 7807 problem details response
 */
// ----------------------------------------------------------------------

void setProblemResponse(Spine::HTTP::Response &theResponse,
                               Spine::HTTP::Status status,
                               const string &title,
                               const string &detail)
{
  Json::Value doc;
  doc["title"] = title;
  doc["status"] = static_cast<int>(status);
  doc["detail"] = detail;
  setJsonResponse(theResponse, doc);
  theResponse.setStatus(status);
  theResponse.setHeader("Content-Type", "application/problem+json");
}

Json::Value makeLink(const string &href,
                            const string &rel,
                            const string &type,
                            const string &title = "")
{
  return Spine::OpenAPI::link(href, rel, type, title);
}

// Redact absolute filesystem paths from a message so internal server paths are not
// leaked to clients through the X-Download-Error response header.
string redactPaths(const string &msg)
{
  vector<string> tokens;
  boost::algorithm::split(tokens, msg, boost::algorithm::is_space());
  for (auto &tok : tokens)
  {
    if (tok.size() > 1 && tok[0] == '/' && tok.find('/', 1) != string::npos)
      tok = "<path>";
  }
  return boost::algorithm::join(tokens, " ");
}

// ----------------------------------------------------------------------
/*!
 * \brief Map OGC output format to download format string
 *
 *        Supports both MIME types (f=application/x-grib2) and short
 *        names (f=GRIB2, f=netcdf) for convenience.
 */
// ----------------------------------------------------------------------

string mapOutputFormat(const string &f)
{
  string fl = Fmi::ascii_tolower_copy(f);

  if (fl == "application/x-grib2" || fl == "grib2")
    return "GRIB2";
  if (fl == "application/x-grib" || fl == "grib1" || fl == "grib")
    return "GRIB1";
  if (fl == "application/netcdf" || fl == "application/x-netcdf" || fl == "netcdf")
    return "NETCDF";
  if (fl == "image/tiff" || fl == "image/geotiff" || fl == "application/x-geotiff" ||
      fl == "geotiff" || fl == "gtiff" || fl == "tiff")
    return "GEOTIFF";
  if (fl == "application/x-fmi-querydata" || fl == "qd" || fl == "querydata")
    return "QD";

  throw Fmi::Exception(BCP, "Unsupported output format: " + f);
}

// ----------------------------------------------------------------------
/*!
 * \brief Split an OGC subset axis value into a low:high range or a single value
 *
 *        Quoted values are split at the colon between the quoted parts. Unquoted
 *        values may also contain colons (ISO times), hence a symmetric range
 *        has an odd number of colons and is split at the middle one, while
 *        a single value has none or an even number of them. The quotes are
 *        removed from the returned values.
 */
// ----------------------------------------------------------------------

vector<string> splitSubsetRange(const string &value)
{
  vector<string> parts;

  if (!value.empty() && (value[0] == '"' || value[0] == '\''))
  {
    const char quote = value[0];
    auto end = value.find(quote, 1);
    if (end == string::npos)
      throw Fmi::Exception(BCP, "Invalid subset value: " + value);
    parts.push_back(value.substr(1, end - 1));

    string rest = value.substr(end + 1);
    boost::trim(rest);
    if (!rest.empty())
    {
      if (rest[0] != ':')
        throw Fmi::Exception(BCP, "Invalid subset value: " + value);
      rest = rest.substr(1);
      boost::trim(rest);
      parts.push_back(rest);
    }
  }
  else if (boost::starts_with(value, "*:"))
  {
    // An open low end; the high end may contain colons
    parts.emplace_back("*");
    parts.push_back(value.substr(2));
  }
  else if (boost::ends_with(value, ":*"))
  {
    // An open high end; the low end may contain colons
    parts.push_back(value.substr(0, value.size() - 2));
    parts.emplace_back("*");
  }
  else
  {
    const auto colons = std::count(value.begin(), value.end(), ':');
    if (colons % 2 == 0)
      parts.push_back(value);
    else
    {
      auto pos = value.find(':');
      for (long i = 0; i < colons / 2; i++)
        pos = value.find(':', pos + 1);

      parts.push_back(value.substr(0, pos));
      parts.push_back(value.substr(pos + 1));
    }
  }

  for (auto &part : parts)
  {
    boost::trim(part);
    if (part.size() >= 2 && (part.front() == '"' || part.front() == '\'') &&
        part.back() == part.front())
      part = part.substr(1, part.size() - 2);
  }

  return parts;
}

// Set the request parameters of a low:high subset range. Empty limits and the open
// ends of the OGC subset syntax (*) are not set.
void setRangeParameters(Spine::HTTP::Request &dlReq,
                        const vector<string> &range,
                        const string &lowName,
                        const string &highName)
{
  if (!range[0].empty() && range[0] != "*")
    dlReq.setParameter(lowName, range[0]);
  if (!range[1].empty() && range[1] != "*")
    dlReq.setParameter(highName, range[1]);
}

// The spatial axes of the subset options
struct SpatialSubset
{
  vector<string> x;         // Range of Lon or E
  vector<string> y;         // Range of Lat or N
  bool geographic = false;  // Lat or Lon given
  bool projected = false;   // E or N given

  bool given() const { return geographic || projected; }
};

// ----------------------------------------------------------------------
/*!
 * \brief Parse OGC subset parameter
 *
 *        OGC subset syntax: subset=axisName(low:high)
 *        Multiple axes are comma-separated or given as separate
 *        subset parameters.
 *
 *        Recognized axes:
 *          pressure(500:850)     → minlevel/maxlevel
 *          height(0:100)         → minlevel/maxlevel (height levels)
 *          time("t1":"t2")       → starttime/endtime
 *          Lat(y1:y2),Lon(x1:x2) → bbox (collected to latRange and lonRange)
 *
 *        Quotes around time values are optional.
 */
// ----------------------------------------------------------------------

void parseSubset(const string &subset, Spine::HTTP::Request &dlReq, SpatialSubset &spatial)
{
  // Split on comma for multiple axes: subset=pressure(500:850),time("2024-01-01":"2024-01-02")
  vector<string> axisDefs;
  boost::split(axisDefs, subset, boost::is_any_of(","));

  for (const auto &axisDef : axisDefs)
  {
    // Find axisName(value)
    auto parenOpen = axisDef.find('(');
    auto parenClose = axisDef.rfind(')');

    if (parenOpen == string::npos || parenClose == string::npos || parenClose <= parenOpen)
      throw Fmi::Exception(BCP, "Invalid subset syntax: " + axisDef);

    string axisName = Fmi::ascii_tolower_copy(axisDef.substr(0, parenOpen));
    boost::trim(axisName);
    string value = axisDef.substr(parenOpen + 1, parenClose - parenOpen - 1);
    boost::trim(value);

    // Split the range before removing the optional quotes, since time values contain colons
    const auto range = splitSubsetRange(value);

    if (axisName == "pressure" || axisName == "height" || axisName == "level")
    {
      // Range: low:high or single value
      if (range.size() == 2)
        setRangeParameters(dlReq, range, "minlevel", "maxlevel");
      else
      {
        // Single level
        dlReq.setParameter("level", range[0]);
      }
    }
    else if (axisName == "time")
    {
      if (dlReq.getParameter("datetime"))
        throw Fmi::Exception(BCP, "Cannot specify datetime and subset axis time simultaneously");

      // Range: t1:t2 or single value
      if (range.size() == 2)
        setRangeParameters(dlReq, range, "starttime", "endtime");
      else
      {
        dlReq.setParameter("starttime", range[0]);
        dlReq.setParameter("endtime", range[0]);
      }
    }
    else if (axisName == "lat" || axisName == "lon")
    {
      spatial.geographic = true;
      (axisName == "lat" ? spatial.y : spatial.x) = range;
    }
    else if (axisName == "n" || axisName == "e")
    {
      spatial.projected = true;
      (axisName == "n" ? spatial.y : spatial.x) = range;
    }
    else
    {
      throw Fmi::Exception(BCP, "Unsupported subset axis: " + axisName);
    }
  }
}

// Set the bbox of the spatial subset ranges: the same area as bbox=lon1,lat1,lon2,lat2, or
// the corners in the CRS of the subset-crs option, easting first
void setSubsetBBox(Spine::HTTP::Request &dlReq, const SpatialSubset &spatial)
{
  if (!spatial.given())
    return;

  if (spatial.geographic && spatial.projected)
    throw Fmi::Exception(BCP, "Cannot specify subset axes of two coordinate systems");

  for (const auto &range : {spatial.y, spatial.x})
    if (range.size() != 2 || range[0].empty() || range[1].empty())
      throw Fmi::Exception(BCP,
                           spatial.projected
                               ? "Subset axes E and N must both be given as ranges low:high"
                               : "Subset axes Lat and Lon must both be given as ranges low:high");

  if (dlReq.getParameter("bbox"))
    throw Fmi::Exception(BCP,
                         spatial.projected
                             ? "Cannot specify bbox and subset axes E and N simultaneously"
                             : "Cannot specify bbox and subset axes Lat and Lon simultaneously");

  dlReq.setParameter(
      "bbox", spatial.x[0] + "," + spatial.y[0] + "," + spatial.x[1] + "," + spatial.y[1]);
}

// ----------------------------------------------------------------------
/*!
 * \brief Parse OGC scale-size parameter
 *
 *        OGC syntax: scale-size=Lon(nx),Lat(ny)
 *        Maps to download gridsize=nx,ny
 *
 *        The axes may be given in either order; values without an
 *        axis name are taken as nx,ny.
 */
// ----------------------------------------------------------------------

string parseScaleSize(const string &scaleSize)
{
  // Extract numeric values from Lon(nx),Lat(ny) or just nx,ny
  vector<string> parts;
  boost::split(parts, scaleSize, boost::is_any_of(","));

  // The values by axis, x first
  vector<string> values(std::max<size_t>(parts.size(), 2));
  vector<bool> given(values.size(), false);

  for (size_t i = 0; i < parts.size(); i++)
  {
    string trimmed = parts[i];
    boost::trim(trimmed);

    auto parenOpen = trimmed.find('(');
    auto parenClose = trimmed.rfind(')');

    size_t axis = i;
    string val = trimmed;

    if (parenOpen != string::npos && parenClose != string::npos && parenClose > parenOpen)
    {
      string axisName = Fmi::ascii_tolower_copy(trimmed.substr(0, parenOpen));
      boost::trim(axisName);

      if (axisName == "lon" || axisName == "long" || axisName == "x" || axisName == "e")
        axis = 0;
      else if (axisName == "lat" || axisName == "y" || axisName == "n")
        axis = 1;
      else
        throw Fmi::Exception(BCP, "Unsupported scale axis: " + trimmed);

      val = trimmed.substr(parenOpen + 1, parenClose - parenOpen - 1);
    }

    if (given[axis])
      throw Fmi::Exception(BCP, "Scale axis given more than once: " + scaleSize);

    boost::trim(val);
    values[axis] = val;
    given[axis] = true;
  }

  // Axes not given are left out, the missing value is reported when the values are parsed
  string result;
  for (size_t i = 0; i < values.size(); i++)
    if (given[i])
      result += (result.empty() ? "" : ",") + values[i];

  return result;
}

// ----------------------------------------------------------------------
/*!
 * \brief Parse OGC scale-factor parameter
 *
 *        A uniform scale factor. Since the download plugin uses
 *        gridstep (integer stepping), a scale-factor of N maps to
 *        gridstep=N,N.
 */
// ----------------------------------------------------------------------

string parseScaleFactor(const string &scaleFactor)
{
  return scaleFactor + "," + scaleFactor;
}

// ----------------------------------------------------------------------
/*!
 * \brief Parse OGC datetime parameter
 *
 *        Supports:
 *          datetime=2024-01-01T00:00:00Z          → single time
 *          datetime=2024-01-01/2024-01-02          → range
 *          datetime=../2024-01-02                  → open start
 *          datetime=2024-01-01/..                  → open end
 */
// ----------------------------------------------------------------------

void parseDatetime(const string &datetime,
                          Spine::HTTP::Request &dlReq)
{
  auto slashPos = datetime.find('/');

  if (slashPos == string::npos)
  {
    // Single instant: exactly one timestep starting at the given time. The time option
    // parser rejects 'timesteps' together with 'endtime', so only starttime is set.
    dlReq.setParameter("starttime", datetime);
    dlReq.setParameter("timesteps", "1");
  }
  else
  {
    string t1 = datetime.substr(0, slashPos);
    string t2 = datetime.substr(slashPos + 1);

    if (t1 != ".." && !t1.empty())
      dlReq.setParameter("starttime", t1);
    if (t2 != ".." && !t2.empty())
      dlReq.setParameter("endtime", t2);
  }
}

// Test whether the projection uses the WGS84 datum or a spherical earth, and no false
// easting/northing or scaling, as newbase projections assume
bool isNewbaseDatum(const Fmi::ProjInfo &projInfo)
{
  auto datum = projInfo.getString("datum");
  auto ellps = projInfo.getString("ellps");
  auto r = projInfo.getDouble("R");
  auto a = projInfo.getDouble("a");
  auto b = projInfo.getDouble("b");

  bool newbaseDatum = ((datum && (*datum == "WGS84")) || (ellps && (*ellps == "sphere")) ||
                       (r && (*r > 0)) || (a && (*a > 0) && ((!b) || (*a == *b))));

  auto x0 = projInfo.getDouble("x_0");
  auto y0 = projInfo.getDouble("y_0");
  auto k0 = projInfo.getDouble("k") ? projInfo.getDouble("k") : projInfo.getDouble("k_0");

  if ((x0 && (*x0 != 0)) || (y0 && (*y0 != 0)) || (k0 && (*k0 != 1)))
    return false;

  return newbaseDatum;
}

// The newbase projection string equivalent to the projection, if there is one
std::optional<string> newbaseProjection(const Fmi::ProjInfo &projInfo, const string &name)
{
  auto getDouble = [&projInfo](const string &param, double defaultValue)
  {
    auto value = projInfo.getDouble(param);
    return (value ? *value : defaultValue);
  };

  double lon0 = getDouble("lon_0", 0);
  double lat0 = getDouble("lat_0", 0);
  double latts = getDouble("lat_ts", lat0);

  if ((name == "eqc") && (lon0 == 0) && (latts == 0))
    return "latlon";
  if ((name == "merc") && (lon0 == 0) && (latts == 0))
    return "mercator";
  // Note: the projection parameters with their full precision, Fmi::to_string would round
  // them to six significant digits
  if (name == "stere")
    return fmt::format("stereographic,{},{},{}", lon0, lat0, latts);
  if (name == "aeqd")
    return fmt::format("equidist,{},{}", lon0, lat0);
  if (name == "lcc")
  {
    double lat1 = getDouble("lat_1", lat0);
    double lat2 = getDouble("lat_2", lat1);
    return fmt::format("lcc,{},{},{},{}", lon0, lat0, lat1, lat2);
  }

  return std::nullopt;
}

// An EPSG code for an EPSG URI or a safe CURIE ([EPSG:n]), other descriptions as such
string plainCrs(const string &crs)
{
  string ret = crs;
  if (ret.size() > 2 && ret.front() == '[' && ret.back() == ']')
    ret = ret.substr(1, ret.size() - 2);

  for (const string prefix : {"http://www.opengis.net/def/crs/EPSG/0/",
                              "https://www.opengis.net/def/crs/EPSG/0/"})
    if (ret.find(prefix) == 0)
      return "EPSG:" + ret.substr(prefix.size());
  return ret;
}

// http://www.opengis.net/def/crs/OGC/1.3/CRS84 and its variants
bool isCRS84(const string &crs)
{
  return (crs.find("CRS84") != string::npos);
}

// ----------------------------------------------------------------------
/*!
 * \brief Translate an OGC crs parameter to a download projection string
 *
 *        OGC CRS URIs and EPSG codes are translated to epsg:n form.
 *        Any other description must be one GDAL understands (e.g. a
 *        WKT or PROJ string); newbase projection strings are not
 *        accepted.
 *
 *        A GDAL description matching a newbase projection is translated
 *        to the equivalent newbase projection string so that the output
 *        is identical to the legacy /download API's. Newbase projections
 *        are taken to use the WGS84 datum or the legacy spherical earth.
 */
// ----------------------------------------------------------------------

string crsToProjection(const string &crs)
{
  // OGC CRS URIs and CURIEs
  if (isCRS84(crs))
    return "epsg:4326";

  string lcrs = Fmi::ascii_tolower_copy(plainCrs(crs));
  if (lcrs.find("epsg:") == 0)
    return lcrs;

  OGRSpatialReference srs;
  if (srs.SetFromUserInput(crs.c_str(),
                           OGRSpatialReference::SET_FROM_USER_INPUT_LIMITATIONS_get()) !=
      OGRERR_NONE)
    throw Fmi::Exception(BCP, "Unsupported crs '" + crs + "'")
        .addParameter("GDAL error", CPLGetLastErrorMsg());

  if (!srs.IsProjected())
    return "latlon";

  char *projStrC = nullptr;
  if ((srs.exportToProj4(&projStrC) != OGRERR_NONE) || !projStrC)
  {
    CPLFree(projStrC);
    throw Fmi::Exception(BCP, "Unsupported crs '" + crs + "'")
        .addParameter("GDAL error", CPLGetLastErrorMsg());
  }

  string projStr(projStrC);
  CPLFree(projStrC);

  Fmi::ProjInfo projInfo(projStr);

  // Newbase projections assume the WGS84 datum or a spherical earth, and
  // no false easting/northing or scaling

  bool newbaseDatum = isNewbaseDatum(projInfo);

  auto name = projInfo.getString("proj");

  if (newbaseDatum && name)
  {
    auto projection = newbaseProjection(projInfo, *name);
    if (projection)
      return *projection;
  }

  // No newbase equivalent; pass the GDAL description through as such

  return crs;
}

// ----------------------------------------------------------------------
/*!
 * \brief Translate OGC API parameters to download parameters
 *
 *        Creates a copy of the HTTP request with OGC parameters
 *        translated to their download-equivalent parameter names.
 *        The modified request can then be passed to the existing
 *        Query constructor and createStreamer() factory.
 *
 *        OGC parameter mapping:
 *
 *          properties → param          (field selection)
 *          bbox       → bbox           (spatial subsetting, same format)
 *          datetime   → starttime/endtime (temporal subsetting)
 *          subset     → level/starttime/endtime/bbox (n-dimensional subsetting)
 *          scale-size → gridsize       (scaling)
 *          scale-factor → gridstep     (uniform scaling)
 *          crs        → projection     (CRS reprojection)
 *          f          → format         (output format)
 */
// ----------------------------------------------------------------------

Spine::HTTP::Request translateRequest(const Spine::HTTP::Request &theRequest,
                                      const string &collectionId,
                                      SpatialSubset &spatial)
{
  Spine::HTTP::Request dlReq = theRequest;

  // Collection ID → producer
  dlReq.setParameter("producer", collectionId);

  // Default source is querydata
  if (!dlReq.getParameter("source"))
    dlReq.setParameter("source", "querydata");

  // properties → param (OGC field selection)
  auto properties = dlReq.getParameter("properties");
  if (properties)
  {
    dlReq.setParameter("param", *properties);
    dlReq.removeParameter("properties");
  }

  // f → format (output format negotiation)
  auto f = dlReq.getParameter("f");
  if (f)
  {
    dlReq.setParameter("format", mapOutputFormat(*f));
    dlReq.removeParameter("f");
  }
  else
  {
    // Default to NetCDF for OGC API
    if (!dlReq.getParameter("format"))
      dlReq.setParameter("format", "NETCDF");
  }

  // datetime → starttime/endtime
  auto datetime = dlReq.getParameter("datetime");
  if (datetime)
  {
    parseDatetime(*datetime, dlReq);
  }

  // subset → level/starttime/endtime/bbox depending on axis
  // (the option may be repeated, one or more axes in each)
  const auto subsets = dlReq.getParameterList("subset");
  if (!subsets.empty())
  {
    for (const auto &subset : subsets)
      parseSubset(subset, dlReq, spatial);
    setSubsetBBox(dlReq, spatial);
    dlReq.removeParameter("subset");
  }

  if (datetime)
    dlReq.removeParameter("datetime");

  // crs → projection
  auto crs = dlReq.getParameter("crs");
  if (crs)
  {
    dlReq.setParameter("projection", crsToProjection(*crs));
    dlReq.removeParameter("crs");
  }

  // scale-size → gridsize
  auto scaleSize = dlReq.getParameter("scale-size");
  if (scaleSize)
  {
    dlReq.setParameter("gridsize", parseScaleSize(*scaleSize));
    dlReq.removeParameter("scale-size");
  }

  // scale-factor → gridstep (approximate: integer stepping)
  auto scaleFactor = dlReq.getParameter("scale-factor");
  if (scaleFactor)
  {
    dlReq.setParameter("gridstep", parseScaleFactor(*scaleFactor));
    dlReq.removeParameter("scale-factor");
  }

  // scale-axes → gridresolution (per-axis scaling)
  auto scaleAxes = dlReq.getParameter("scale-axes");
  if (scaleAxes)
  {
    dlReq.setParameter("gridresolution", parseScaleSize(*scaleAxes));
    dlReq.removeParameter("scale-axes");
  }

  // bbox is the same format in both APIs: bbox=minlon,minlat,maxlon,maxlat
  // No translation needed, except for the bbox-crs and subset-crs options (see lonLatBBox)

  return dlReq;
}

// ----------------------------------------------------------------------
/*!
 * \brief Ignore the request options disabled for the producer
 *
 *        As in the download API, a disabled option (by its download name,
 *        e.g. gridsize for scale-size) gets its default value. The collection,
 *        data source and fields are not options of the producer. Disabling
 *        format means querydata output is not available, as the collection
 *        description and the API definition say.
 */
// ----------------------------------------------------------------------

void removeDisabledParameters(Spine::HTTP::Request &dlReq, const Producer &producer)
{
  for (const auto &name : producer.disabledReqParams)
  {
    if (name == "producer" || name == "source" || name == "param")
      continue;

    if (name != "format")
      dlReq.removeParameter(name);
    else if (Fmi::ascii_toupper_copy(Spine::optional_string(dlReq.getParameter(name), "")) == "QD")
      throw Fmi::Exception(BCP, "Querydata output is not available for the collection");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get the MIME type for a download format
 */
// ----------------------------------------------------------------------

string getMimeType(OutputFormat fmt)
{
  switch (fmt)
  {
    case Grib1:
      return "application/x-grib";
    case Grib2:
      return "application/x-grib2";
    case NetCdf:
      return "application/netcdf";
    case GeoTiff:
      return "image/tiff";
    case QD:
      return "application/x-fmi-querydata";
    default:
      return "application/octet-stream";
  }
}

// Parse the data source and check grid data is available if needed
void parseDataSource(const Spine::HTTP::Request &req,
                     ReqParams &reqParams,
                     const Engine::Grid::Engine *gridEngine)
{
  reqParams.source = Spine::optional_string(req.getParameter("source"), "querydata");

  if (reqParams.source == "querydata")
    reqParams.dataSource = QueryData;
  else if (reqParams.source == "gridmapping")
    reqParams.dataSource = GridMapping;
  else if (reqParams.source == "grid" || reqParams.source == "gridcontent")
  {
    reqParams.source = "gridcontent";
    reqParams.dataSource = GridContent;
  }
  else
    throw Fmi::Exception(BCP, "Unknown source: " + reqParams.source);

  if (reqParams.dataSource != QueryData)
  {
    if (!gridEngine)
      throw Fmi::Exception(BCP, "Grid data is not available");
    if (!(gridEngine->isEnabled()))
      throw Fmi::Exception(BCP, "Grid data is disabled");
  }
}

// Parse time parameters
void parseTimeParams(const Spine::HTTP::Request &req, ReqParams &reqParams)
{
  reqParams.startTime = Spine::optional_string(req.getParameter("starttime"), "");
  reqParams.endTime = Spine::optional_string(req.getParameter("endtime"), "");
  reqParams.originTime = Spine::optional_string(req.getParameter("origintime"), "");
  reqParams.timeSteps = Spine::optional_unsigned_long(req.getParameter("timesteps"), 0);
  reqParams.maxTimeSteps = 0;

  string timeStepStr = Spine::optional_string(req.getParameter("timestep"), "");
  reqParams.timeStep = ((timeStepStr != "data")
                            ? Spine::optional_unsigned_long(req.getParameter("timestep"), 0)
                            : 0);

  if (reqParams.startTime == "data")
    reqParams.startTime.clear();
  if (reqParams.endTime == "data")
    reqParams.endTime.clear();
  if (reqParams.originTime == "data")
    reqParams.originTime.clear();
}

// Parse datum
void parseDatum(const Spine::HTTP::Request &req, ReqParams &reqParams)
{
  reqParams.datum = Spine::optional_string(req.getParameter("datum"), "");
  if (!reqParams.datum.empty())
  {
    if (!Datum::parseDatumShift(reqParams.datum, reqParams.datumShift))
      throw Fmi::Exception(BCP, "Invalid datum selected");
  }
  else
  {
    reqParams.datumShift = Datum::DatumShift::None;
  }
}

// Parse projection
void parseProjection(const Spine::HTTP::Request &req, ReqParams &reqParams)
{
  reqParams.projection = Spine::optional_string(req.getParameter("projection"), "");

  if (reqParams.dataSource == QueryData && !reqParams.projection.empty())
  {
    // Simplified projection type detection for EPSG codes
    string proj = Fmi::ascii_tolower_copy(reqParams.projection);
    if (proj.find("epsg:") == 0)
    {
      reqParams.projType = P_Epsg;
      reqParams.epsgCode = Fmi::stoul(proj.substr(5));
      reqParams.areaClassId = A_Native;

      // Check if it's a geographic CRS (treat as latlon for cropping)
      OGRSpatialReference srs;
      if (srs.importFromEPSG(reqParams.epsgCode) == OGRERR_NONE && !srs.IsProjected())
      {
        reqParams.projection = "latlon";
        reqParams.projType = P_LatLon;
        reqParams.areaClassId = A_LatLon;
      }
      else if (reqParams.datumShift == Datum::DatumShift::None)
      {
        reqParams.datumShift = Datum::DatumShift::Fmi;
      }
    }
    else if (proj == "latlon")
    {
      reqParams.projType = P_LatLon;
      reqParams.areaClassId = A_LatLon;
    }
    else
    {
      reqParams.projType = P_Native;
      reqParams.areaClassId = A_Native;
    }
  }
  else
  {
    reqParams.projType = P_Native;
    reqParams.areaClassId = A_Native;
  }
}

// Parse bounding box, grid center, size, resolution and step
void parseGridParams(const Spine::HTTP::Request &req, ReqParams &reqParams)
{
  // Bounding box (same format in both APIs)
  reqParams.bbox = reqParams.origBBox = Spine::optional_string(req.getParameter("bbox"), "");

  if (!reqParams.bbox.empty())
    reqParams.bboxRect = nPairsOfValues<double>(reqParams.bbox, "bbox", 2);

  // Grid center lon,lat and width and height in km; lon,lat,width,height
  reqParams.gridCenter = Spine::optional_string(req.getParameter("gridcenter"), "");

  if (!reqParams.gridCenter.empty())
  {
    if (reqParams.bboxRect)
      throw Fmi::Exception(BCP, "Cannot specify gridcenter and bbox simultaneously");

    reqParams.gridCenterLL = nPairsOfValues<double>(reqParams.gridCenter, "gridcenter", 2);
  }

  // Grid size (translated from scale-size)
  reqParams.gridSize = Spine::optional_string(req.getParameter("gridsize"), "");
  if (!reqParams.gridSize.empty())
    reqParams.gridSizeXY = nPairsOfValues<unsigned int>(reqParams.gridSize, "gridsize", 1);

  // Grid resolution (translated from scale-axes)
  reqParams.gridResolution = Spine::optional_string(req.getParameter("gridresolution"), "");
  if (!reqParams.gridResolution.empty())
  {
    if (reqParams.gridSizeXY)
      throw Fmi::Exception(BCP, "Cannot specify both scale-size and scale-axes");
    reqParams.gridResolutionXY =
        nPairsOfValues<double>(reqParams.gridResolution, "gridresolution", 1);
  }

  // Grid step (translated from scale-factor)
  reqParams.gridStep = Spine::optional_string(req.getParameter("gridstep"), "");
  if (!reqParams.gridStep.empty())
  {
    reqParams.gridStepXY = nPairsOfValues<unsigned int>(reqParams.gridStep, "gridstep", 1);

    for (const auto &xy : *reqParams.gridStepXY)
      if (xy.first == 0 || xy.second == 0)
        throw Fmi::Exception(BCP, "gridstep components must be greater than zero");
  }
}

// Parse output format
void parseOutputFormat(const Spine::HTTP::Request &req, ReqParams &reqParams)
{
  reqParams.format = Spine::optional_string(req.getParameter("format"), "NETCDF");
  Fmi::ascii_toupper(reqParams.format);

  if (reqParams.format == "GRIB1")
    reqParams.outputFormat = Grib1;
  else if (reqParams.format == "GRIB2")
    reqParams.outputFormat = Grib2;
  else if (reqParams.format == "NETCDF")
    reqParams.outputFormat = NetCdf;
  else if ((reqParams.format == "GEOTIFF") || (reqParams.format == "GTIFF") ||
           (reqParams.format == "TIFF"))
    reqParams.outputFormat = GeoTiff;
  else if (reqParams.format == "QD")
  {
    if (reqParams.dataSource != QueryData)
      throw Fmi::Exception(BCP, "Querydata format not supported with grid data");
    reqParams.outputFormat = QD;
  }
  else
    throw Fmi::Exception(BCP, "Unsupported output format: " + reqParams.format);

  // Stepping is not applicable to querydata output (as in the /download interface)
  if ((reqParams.outputFormat == QD) && (!reqParams.gridStep.empty()))
    throw Fmi::Exception(BCP, "Cannot specify scale-factor when using qd format");
}

// Parse packing type and bitspervalue for grib
void parsePacking(const Spine::HTTP::Request &req, ReqParams &reqParams, const Config &config)
{
  reqParams.packing = Spine::optional_string(req.getParameter("packing"), "");
  Fmi::ascii_tolower(reqParams.packing);

  auto bitsPerValue = Spine::optional_string(req.getParameter("bitspervalue"), "");

  if (reqParams.packing.empty() != bitsPerValue.empty())
    throw Fmi::Exception(BCP, "Both packing and bitspervalue must be given");

  if (!reqParams.packing.empty())
  {
    if ((reqParams.outputFormat != Grib1) && (reqParams.outputFormat != Grib2))
      throw Fmi::Exception(BCP, "Packing can be specified with grib format only")
          .addParameter("packing", reqParams.packing);

    auto msg = config.packingErrorMessage(reqParams.packing);
    if (!msg.empty())
      throw Fmi::Exception(BCP, msg).addParameter("packing", reqParams.packing);
  }

  try
  {
    if (!bitsPerValue.empty())
    {
      auto bpv = Fmi::stoi(bitsPerValue);

      if ((bpv < 0) || (bpv > 32))
        throw Fmi::Exception(BCP, "");

      reqParams.bitsPerValue = bpv;
    }
  }
  catch (...)
  {
    throw Fmi::Exception(BCP, "Invalid packing bitspervalue, must be in range 0-32");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Fill ReqParams from a translated download-style request
 *
 *        This mirrors the getRequestParams() logic in download/Handler.cpp
 *        but simplified for OGC API use: the per-producer disabled
 *        parameters are already removed, simplified format validation, etc.
 */
// ----------------------------------------------------------------------

const Producer &fillReqParams(const Spine::HTTP::Request &req,
                                     ReqParams &reqParams,
                                     Config &config,
                                     const Engine::Querydata::Engine &qEngine,
                                     const Engine::Grid::Engine *gridEngine)
{
  try
  {
    // Data source
    static Producer dummyProducer;
    parseDataSource(req, reqParams, gridEngine);

    // Producer (set by translateRequest from collection ID)
    reqParams.producer = Spine::optional_string(req.getParameter("producer"), "");

    if (reqParams.producer.empty())
      reqParams.producer = config.defaultProducerName();

    const Producer &producer = (reqParams.dataSource == QueryData)
                                   ? config.getProducer(reqParams.producer, qEngine)
                                   : dummyProducer;

    if (reqParams.producer.empty())
      throw Fmi::Exception(BCP, "No producer / collection specified");

    // Time parameters (already translated by parseDatetime/parseSubset)
    parseTimeParams(req, reqParams);

    // Levels (already translated by parseSubset)
    reqParams.minLevel = Spine::optional_int(req.getParameter("minlevel"), -1);
    reqParams.maxLevel = Spine::optional_int(req.getParameter("maxlevel"), -1);
    reqParams.minHeight = reqParams.maxHeight = -1;

    // Datum
    parseDatum(req, reqParams);

    // Projection (already translated by translateRequest from crs)
    parseProjection(req, reqParams);

    // Bounding box, grid center, size, resolution and step
    parseGridParams(req, reqParams);

    // Output format
    parseOutputFormat(req, reqParams);

    // Packing type and bitspervalue for grib
    parsePacking(req, reqParams, config);

    // GRIB2 tables version
    reqParams.grib2TablesVersion =
        ((reqParams.outputFormat == Grib2)
             ? Spine::optional_unsigned_long(req.getParameter("tablesversion"),
                                            config.getGrib2TablesVersionDefault())
             : 0);

    // Check against the valid range as the /download interface does. The default range
    // is [0-0] letting all values thru
    auto tablesVersionRange = config.getGrib2TablesVersionRange();

    if ((reqParams.grib2TablesVersion > 0) && (tablesVersionRange.second > 0) &&
        ((reqParams.grib2TablesVersion < tablesVersionRange.first) ||
         (reqParams.grib2TablesVersion > tablesVersionRange.second)))
      throw Fmi::Exception(BCP,
                           "'tablesversion' must be between " +
                               Fmi::to_string(tablesVersionRange.first) + " and " +
                               Fmi::to_string(tablesVersionRange.second));

    // Block sizes and chunk size (not typically used via OGC API)
    reqParams.gridParamBlockSize = 0;
    reqParams.gridTimeBlockSize = 0;
    reqParams.chunkSize = 0;
    reqParams.test = 0;

    return producer;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Initialize handler
 */
// ----------------------------------------------------------------------

void CoveragesHandler::init(Config &config,
                            Engine::Querydata::Engine *qEngine,
                            Engine::Grid::Engine *gridEngine,
                            Engine::Geonames::Engine *geoEngine)
{
  itsConfig = &config;
  itsQEngine = qEngine;
  itsGridEngine = gridEngine;
  itsGeoEngine = geoEngine;

  // The OpenAPI definition lists the configured producers, it is generated once
  auto settings = Spine::OpenAPI::Settings::parse(config.config());
  if (settings.enabled)
  {
    itsApi = std::make_unique<Spine::OpenAPI::Publisher>(std::move(settings));
    itsApi->publish(Coverages::apiDefinition(config, itsApi->settings()));
    itsApi->addToCatalog(
        COVERAGES_ROOT, Coverages::API_TITLE, Coverages::API_DESCRIPTION, "coverages");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Route OGC API Coverages requests
 *
 *   /coverages                              → landing page
 *   /coverages/conformance                  → conformance declaration
 *   /coverages/collections                  → list collections
 *   /coverages/collections/{id}             → collection metadata
 *   /coverages/collections/{id}/schema      → field schema
 *   /coverages/collections/{id}/coverage    → coverage data
 */
// ----------------------------------------------------------------------

// ----------------------------------------------------------------------
/*!
 * \brief 404 Not Found as RFC 7807 problem details
 */
// ----------------------------------------------------------------------

namespace
{
void notFound(const Spine::HTTP::Request &theRequest, Spine::HTTP::Response &theResponse)
{
  setProblemResponse(theResponse,
                     Spine::HTTP::Status::not_found,
                     "Not Found",
                     "Unknown resource: " + theRequest.getResource());
}

void unknownCollection(const std::string &collectionId, Spine::HTTP::Response &theResponse)
{
  setProblemResponse(theResponse,
                     Spine::HTTP::Status::not_found,
                     "Not Found",
                     "Unknown collection: " + collectionId);
}

// Querydata producers are available only if enabled in the configuration
bool enabledProducer(const Config &config, const std::string &collectionId)
{
  const auto &producers = config.getProducers();
  return (producers.find(collectionId) != producers.end());
}
}  // namespace

void CoveragesHandler::requestHandler(const Spine::Reactor& /* theReactor */,
                                      const Spine::HTTP::Request &theRequest,
                                      Spine::HTTP::Response &theResponse)
{
  try
  {
    try
    {
      auto parts = splitPath(theRequest.getResource());

      // parts[0] == "coverages"
      // Dispatch based on remaining path segments

      if (parts.size() <= 1)
      {
        // /coverages or /coverages/
        handleLandingPage(theRequest, theResponse);
      }
      else if (parts[1] == "conformance")
      {
        handleConformance(theRequest, theResponse);
      }
      else if (parts[1] == "collections")
      {
        if (parts.size() == 2)
        {
          // /coverages/collections
          handleCollections(theRequest, theResponse);
        }
        else if (parts.size() == 3)
        {
          // /coverages/collections/{collectionId}
          handleCollection(theRequest, theResponse, parts[2]);
        }
        else if (parts.size() == 4)
        {
          if (parts[3] == "schema")
            handleSchema(theRequest, theResponse, parts[2]);
          else if (parts[3] == "outline")
            handleOutline(theRequest, theResponse, parts[2]);
          else if (parts[3] == "coverage")
            handleCoverage(theRequest, theResponse, parts[2]);
          else
            notFound(theRequest, theResponse);
        }
        else
          notFound(theRequest, theResponse);
      }
      else if (parts[1] == "api" && itsApi &&
               Spine::OpenAPI::Publisher::isApiResource(theRequest.getResource(), COVERAGES_ROOT))
      {
        // The OpenAPI definition and its documentation
        itsApi->handle(theRequest,
                       theResponse,
                       COVERAGES_ROOT,
                       Spine::OpenAPI::serverUrl(theRequest, COVERAGES_ROOT));
      }
      else
        notFound(theRequest, theResponse);
    }
    catch (...)
    {
      // The server answers a cancelled request
      Fmi::rethrow_if_cancelled();

      Fmi::Exception exception(BCP, "Request processing exception!", nullptr);
      exception.addParameter("URI", theRequest.getURI());
      exception.addParameter("ClientIP", theRequest.getClientIP());
      exception.addParameter("HostName",
                             Spine::HostInfo::getHostName(theRequest.getClientIP()));

      const bool check_token = false;
      auto apikey = Spine::FmiApiKey::getFmiApiKey(theRequest, check_token);
      exception.addParameter("Apikey", (apikey ? *apikey : std::string("-")));

      exception.printError();

      std::string msg = exception.what();
      boost::algorithm::replace_all(msg, "\n", " ");
      msg = redactPaths(msg);
      msg = msg.substr(0, 300);

      // OGC API - Common: an RFC 7807 problem details body. The X-Download-Error header is
      // kept for the clients which read the error from it.
      setProblemResponse(theResponse, Spine::HTTP::Status::bad_request, "Bad Request", msg);
      theResponse.setHeader("X-Download-Error", msg);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief OGC API landing page
 */
// ----------------------------------------------------------------------

void CoveragesHandler::handleLandingPage(const Spine::HTTP::Request &theRequest,
                                         Spine::HTTP::Response &theResponse)
{
  const auto base = Spine::OpenAPI::serverUrl(theRequest, COVERAGES_ROOT);

  Json::Value doc;
  doc["title"] = "SmartMet Server - OGC API Coverages";
  doc["description"] = "OGC API Coverages interface to SmartMet meteorological data";
  auto &links = doc["links"];
  links.append(makeLink(base, "self", "application/json", "This document"));
  if (itsApi)
  {
    links.append(Spine::OpenAPI::serviceDescLink(base));
    if (itsApi->settings().ui)
      links.append(Spine::OpenAPI::serviceDocLink(base));
  }
  // OGC API - Common requires the URI relation types, some clients look for the short ones
  for (const char *rel : {Spine::OpenAPI::REL_CONFORMANCE, "conformance"})
    links.append(
        makeLink(base + "/conformance", rel, "application/json", "Conformance declaration"));
  for (const char *rel : {Spine::OpenAPI::REL_DATA, "data"})
    links.append(makeLink(base + "/collections", rel, "application/json", "Collections"));

  setJsonResponse(theResponse, doc);
}

// ----------------------------------------------------------------------
/*!
 * \brief OGC API conformance declaration
 */
// ----------------------------------------------------------------------

void CoveragesHandler::handleConformance(const Spine::HTTP::Request & /* theRequest */,
                                         Spine::HTTP::Response &theResponse)
{
  Json::Value doc;
  auto &classes = doc["conformsTo"];
  classes = Json::Value(Json::arrayValue);
  for (const auto &uri : Coverages::conformanceClasses())
    classes.append(uri);
  setJsonResponse(theResponse, doc);
}

// ----------------------------------------------------------------------
/*!
 * \brief The description of a collection
 */
// ----------------------------------------------------------------------

namespace
{
string isoTime(const Fmi::DateTime& t)
{
  return Fmi::date_time::to_iso_extended_string(t) + "Z";
}

// ISO 8601 duration of a time step in minutes
string isoDuration(long minutes)
{
  if (minutes > 0 && minutes % 1440 == 0)
    return "P" + Fmi::to_string(minutes / 1440) + "D";
  if (minutes > 0 && minutes % 60 == 0)
    return "PT" + Fmi::to_string(minutes / 60) + "H";
  return "PT" + Fmi::to_string(minutes) + "M";
}

// The constant step of sorted times in minutes, or 0 if the steps vary
long timeStep(const std::list<Fmi::DateTime>& times)
{
  long step = 0;
  const Fmi::DateTime* previous = nullptr;
  for (const auto& t : times)
  {
    if (previous != nullptr)
    {
      const long minutes = (t - *previous).total_seconds() / 60;
      if (step == 0)
        step = minutes;
      else if (minutes != step)
        return 0;
    }
    previous = &t;
  }
  return step;
}

Json::Value temporalExtent(const std::list<Fmi::DateTime>& times, const Fmi::DateTime& origin)
{
  Json::Value temporal;
  if (times.empty())
    return temporal;
  Json::Value interval(Json::arrayValue);
  interval.append(isoTime(times.front()));
  interval.append(isoTime(times.back()));
  temporal["interval"].append(interval);
  temporal["trs"] = "http://www.opengis.net/def/uom/ISO-8601/0/Gregorian";
  temporal["grid"]["cellsCount"] = static_cast<Json::UInt64>(times.size());
  const auto step = timeStep(times);
  if (step > 0)
    temporal["grid"]["resolution"] = isoDuration(step);
  else
    for (const auto& t : times)
      temporal["grid"]["coordinates"].append(isoTime(t));
  if (!origin.is_not_a_date_time())
    temporal["x-smartmet-origintime"] = isoTime(origin);
  return temporal;
}

Json::Value bboxValue(double xmin, double ymin, double xmax, double ymax)
{
  Json::Value bbox(Json::arrayValue);
  for (double v : {xmin, ymin, xmax, ymax})
    bbox.append(v);
  return bbox;
}

// The extent of querydata. The native grid is described in the x-smartmet-grid extension:
// the WKT of the projection, the grid size and resolution and the corners.
Json::Value querydataExtent(const Engine::Querydata::MetaData& md)
{
  Json::Value extent;
  auto& spatial = extent["spatial"];
  const auto& lon = md.wgs84Envelope.getRangeLon();
  const auto& lat = md.wgs84Envelope.getRangeLat();

  // The longitudes of a grid in the Pacific view are 0...360. A box crossing the antimeridian
  // has minx > maxx, as in OGC API - Common
  double west = lon.getMin();
  double east = lon.getMax();
  if (east - west >= 359)
  {
    west = -180;
    east = 180;
  }
  else if (east > 180)
  {
    east -= 360;
    if (west >= 180)
      west -= 360;
  }

  spatial["bbox"].append(bboxValue(west, lat.getMin(), east, lat.getMax()));
  spatial["crs"] = "http://www.opengis.net/def/crs/OGC/1.3/CRS84";

  auto& grid = extent["x-smartmet-grid"];
  grid["wkt"] = md.WKT;
  grid["width"] = md.xNumber;
  grid["height"] = md.yNumber;
  grid["resolution_km"].append(md.xResolution);
  grid["resolution_km"].append(md.yResolution);
  auto& corners = grid["corners"];
  const auto corner = [](double x, double y)
  {
    Json::Value c(Json::arrayValue);
    c.append(x);
    c.append(y);
    return c;
  };
  corners["bottomleft"] = corner(md.bllon, md.bllat);
  corners["bottomright"] = corner(md.brlon, md.brlat);
  corners["topleft"] = corner(md.ullon, md.ullat);
  corners["topright"] = corner(md.urlon, md.urlat);

  extent["temporal"] = temporalExtent(md.times, md.originTime);

  if (md.levels.size() > 1)
  {
    auto& vertical = extent["vertical"];
    double vmin = md.levels.front().value;
    double vmax = vmin;
    for (const auto& level : md.levels)
    {
      vmin = std::min<double>(vmin, level.value);
      vmax = std::max<double>(vmax, level.value);
      vertical["grid"]["coordinates"].append(level.value);
    }
    Json::Value interval(Json::arrayValue);
    interval.append(vmin);
    interval.append(vmax);
    vertical["interval"].append(interval);
    vertical["x-smartmet-leveltype"] = md.levels.front().type;
  }
  return extent;
}

// The metadata of a querydata producer: that of the latest file. Coverages of multifile
// producers are read across the files, hence the times and parameters of all the files
// are included for them.
std::optional<Engine::Querydata::MetaData> querydataMetadata(
    const Engine::Querydata::Engine& qEngine, const std::string& producer)
{
  Engine::Querydata::MetaQueryOptions options;
  options.setProducer(producer);
  const auto metadata = qEngine.getEngineMetadata(options);
  if (metadata.empty())
    return {};

  auto md = metadata.back();
  if (metadata.size() == 1 || !qEngine.getProducerConfig(producer).ismultifile)
    return md;

  std::set<Fmi::DateTime> times;
  std::set<std::string> names;
  for (const auto& p : md.parameters)
    names.insert(p.name);

  for (const auto& file : metadata)
  {
    times.insert(file.times.begin(), file.times.end());
    for (const auto& p : file.parameters)
      if (names.insert(p.name).second)
        md.parameters.push_back(p);
  }
  md.times.assign(times.begin(), times.end());
  return md;
}

// The envelope of the corners of a grid
LonLatEnvelope cornerEnvelope(const Engine::Grid::MetaData& md)
{
  // The west edge from the left corners and the east edge from the right ones: taking the
  // extremes of all the corners fails for grids crossing the antimeridian, and for global
  // grids whose corners are at 0 and 359.9 (= -0.1) degrees
  LonLatEnvelope e;
  e.west = std::min(md.latlon_bottomLeft.x(), md.latlon_topLeft.x());
  e.east = std::max(md.latlon_bottomRight.x(), md.latlon_topRight.x());
  if (e.east <= e.west)
    e.east += 360;
  e.south = 90;
  e.north = -90;
  for (const auto& c :
       {md.latlon_bottomLeft, md.latlon_bottomRight, md.latlon_topLeft, md.latlon_topRight})
  {
    e.south = std::min(e.south, c.y());
    e.north = std::max(e.north, c.y());
  }
  return e;
}

// The envelope of the edges of a grid which is not a longitude-latitude grid: the edges of a
// projected or a rotated grid reach beyond its corners, and the grid may contain a pole
std::optional<LonLatEnvelope> edgeEnvelope(const Engine::Grid::MetaData& md)
{
  try
  {
    if (md.projectionId == T::GridProjectionValue::LatLon)
      return {};

    const auto grid = Identification::gridDef.getGrib2DefinitionByGeometryId(md.geometryId);
    if (!grid)
      return {};

    return gridEnvelope(*grid);
  }
  catch (...)
  {
    Fmi::rethrow_if_cancelled();
    return {};
  }
}

// The longitude-latitude bounding box of grids
struct LonLatBox
{
  double xmin = 180;
  double ymin = 90;
  double xmax = -180;
  double ymax = -90;

  void add(const Engine::Grid::MetaData& md)
  {
    auto e = edgeEnvelope(md);
    if (!e)
      e = cornerEnvelope(md);

    if (e->east - e->west >= 359)
    {
      xmin = -180;
      xmax = 180;
    }
    else
    {
      // A box crossing the antimeridian has minx > maxx, as in OGC API - Common
      xmin = std::min(xmin, e->west);
      xmax = std::max(xmax, e->east > 180 ? e->east - 360 : e->east);
    }
    ymin = std::min(ymin, e->south);
    ymax = std::max(ymax, e->north);
  }
};

// One geometry of grid data, the corners in longitude and latitude as for querydata
Json::Value gridGeometry(const Engine::Grid::MetaData& md)
{
  const auto corner = [](const T::Coordinate& c)
  {
    Json::Value v(Json::arrayValue);
    v.append(c.x());
    v.append(c.y());
    return v;
  };
  Json::Value grid;
  grid["geometry"] = md.geometryId;
  grid["projection"] = md.projectionName;
  grid["wkt"] = md.wkt;
  grid["width"] = md.xNumber;
  grid["height"] = md.yNumber;
  grid["corners"]["bottomleft"] = corner(md.latlon_bottomLeft);
  grid["corners"]["bottomright"] = corner(md.latlon_bottomRight);
  grid["corners"]["topleft"] = corner(md.latlon_topLeft);
  grid["corners"]["topright"] = corner(md.latlon_topRight);
  return grid;
}

// The temporal extent of the times of a generation, invalid times ignored
Json::Value gridTemporalExtent(const std::set<std::string>& times, const std::string& generation)
{
  std::list<Fmi::DateTime> parsed;
  for (const auto& t : times)
  {
    try
    {
      parsed.push_back(Fmi::DateTime::from_iso_string(t));
    }
    catch (...)
    {
    }
  }
  Fmi::DateTime origin;
  try
  {
    origin = Fmi::DateTime::from_iso_string(generation);
  }
  catch (...)
  {
  }
  return temporalExtent(parsed, origin);
}

Json::Value gridVerticalExtent(const std::set<int>& levels, const std::string& level_name)
{
  Json::Value vertical;
  Json::Value interval(Json::arrayValue);
  interval.append(*levels.begin());
  interval.append(*levels.rbegin());
  vertical["interval"].append(interval);
  for (int level : levels)
    vertical["grid"]["coordinates"].append(level);
  vertical["x-smartmet-leveltype"] = level_name;
  return vertical;
}

// The extent of grid data: the union of the geometries of the latest generation, each
// described in x-smartmet-grids
Json::Value gridExtent(const std::list<Engine::Grid::MetaData>& metadata)
{
  Json::Value extent;
  if (metadata.empty())
    return extent;

  // The latest generation
  std::string latest;
  for (const auto& md : metadata)
    latest = std::max(latest, md.analysisTime);

  LonLatBox box;
  std::set<std::string> times;
  std::set<int> levels;
  std::set<int> geometries;
  std::string level_name;
  Json::Value grids(Json::arrayValue);
  for (const auto& md : metadata)
  {
    if (md.analysisTime != latest)
      continue;
    times.insert(md.times.begin(), md.times.end());
    if (level_name.empty() || level_name == md.levelName)
    {
      level_name = md.levelName;
      levels.insert(md.levels.begin(), md.levels.end());
    }
    if (geometries.insert(md.geometryId).second)
    {
      box.add(md);
      grids.append(gridGeometry(md));
    }
  }
  if (box.ymin > box.ymax)
    return extent;

  extent["spatial"]["bbox"].append(bboxValue(box.xmin, box.ymin, box.xmax, box.ymax));
  extent["spatial"]["crs"] = "http://www.opengis.net/def/crs/OGC/1.3/CRS84";
  extent["x-smartmet-grids"] = grids;
  extent["temporal"] = gridTemporalExtent(times, latest);
  if (levels.size() > 1)
    extent["vertical"] = gridVerticalExtent(levels, level_name);
  return extent;
}

Json::Value collectionDescription(const string& base,
                                  const string& id,
                                  const Producer* producer,
                                  const Json::Value& extent = Json::Value())
{
  const auto href = base + "/collections/" + id;

  Json::Value doc;
  doc["id"] = id;
  doc["title"] = id;
  auto &links = doc["links"];
  links.append(makeLink(href, "self", "application/json"));
  links.append(
      makeLink(href + "/coverage", "http://www.opengis.net/def/rel/ogc/1.0/coverage", "application/netcdf"));

  if (producer == nullptr)
    return doc;

  doc["description"] = "Coverage collection for producer " + id;
  links.append(makeLink(href + "/schema", "describedby", "application/json"));
  doc["extent"] = (extent.isObject() ? extent : Json::Value(Json::objectValue));

  // Output formats the producer allows
  auto &formats = doc["outputFormats"];
  std::set<string> media_types;
  for (const auto &format : Coverages::outputFormats())
    if (format.second != "application/x-fmi-querydata" || !producer->disabledReqParam("format"))
      if (media_types.insert(format.second).second)
        formats.append(format.second);

  doc["crs"].append("http://www.opengis.net/def/crs/OGC/1.3/CRS84");
  return doc;
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief The extent of a collection from the querydata or grid engine metadata
 *
 * Null if neither engine knows the producer.
 */
// ----------------------------------------------------------------------

Json::Value CoveragesHandler::extent(const std::string& collectionId) const
{
  try
  {
    if (itsQEngine != nullptr && enabledProducer(*itsConfig, collectionId))
    {
      const auto metadata = querydataMetadata(*itsQEngine, collectionId);
      if (metadata)
        return querydataExtent(*metadata);
    }
    if (itsGridEngine != nullptr && itsGridEngine->isEnabled())
    {
      auto metadata = itsGridEngine->getEngineMetadata(collectionId.c_str());
      if (!metadata.empty())
        return gridExtent(metadata);
    }
    return {};
  }
  catch (...)
  {
    Fmi::rethrow_if_cancelled();
    // Missing metadata must not break the collection listing
    return {};
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief List available collections (producers)
 */
// ----------------------------------------------------------------------

void CoveragesHandler::handleCollections(const Spine::HTTP::Request &theRequest,
                                         Spine::HTTP::Response &theResponse)
{
  const auto base = Spine::OpenAPI::serverUrl(theRequest, COVERAGES_ROOT);

  Json::Value doc;
  doc["links"].append(makeLink(base + "/collections", "self", "application/json"));
  auto &collections = doc["collections"];
  collections = Json::Value(Json::arrayValue);
  for (const auto &entry : itsConfig->getProducers())
    collections.append(
        collectionDescription(base, entry.first, &entry.second, extent(entry.first)));

  setJsonResponse(theResponse, doc);
}

// ----------------------------------------------------------------------
/*!
 * \brief Single collection metadata
 */
// ----------------------------------------------------------------------

void CoveragesHandler::handleCollection(const Spine::HTTP::Request &theRequest,
                                        Spine::HTTP::Response &theResponse,
                                        const std::string &collectionId)
{
  const auto base = Spine::OpenAPI::serverUrl(theRequest, COVERAGES_ROOT);
  const auto &producers = itsConfig->getProducers();
  auto it = producers.find(collectionId);

  // A collection not in the configuration is still allowed if the grid engine knows the
  // producer, with minimal metadata
  const Producer *producer = (it == producers.end() ? nullptr : &it->second);
  const auto ext = extent(collectionId);

  if (producer == nullptr && !ext.isObject())
  {
    unknownCollection(collectionId, theResponse);
    return;
  }

  setJsonResponse(theResponse, collectionDescription(base, collectionId, producer, ext));
}

// ----------------------------------------------------------------------
/*!
 * \brief Collection schema (field/parameter descriptions)
 */
// ----------------------------------------------------------------------

// ----------------------------------------------------------------------
/*!
 * \brief The parameters of a collection from the engine metadata
 *
 * By lower case name. Empty if neither engine
 * knows the producer.
 */
// ----------------------------------------------------------------------

std::map<std::string, CoveragesHandler::ParameterInfo> CoveragesHandler::parameters(
    const std::string& collectionId) const
{
  std::map<std::string, ParameterInfo> ret;
  try
  {
    if (itsQEngine != nullptr && enabledProducer(*itsConfig, collectionId))
    {
      const auto metadata = querydataMetadata(*itsQEngine, collectionId);
      if (metadata)
      {
        for (const auto& p : metadata->parameters)
          ret[boost::algorithm::to_lower_copy(p.name)] = {
              p.name, Fmi::latin1_to_utf8(p.description), ""};
        return ret;
      }
    }
    if (itsGridEngine != nullptr && itsGridEngine->isEnabled())
    {
      for (const auto& md : itsGridEngine->getEngineMetadata(collectionId.c_str()))
        for (const auto& p : md.parameters)
          ret[boost::algorithm::to_lower_copy(p.parameterName)] = {
              p.parameterName, p.parameterDescription, p.parameterUnits};
    }
  }
  catch (...)
  {
    Fmi::rethrow_if_cancelled();
    // Missing metadata must not break the schema
  }
  return ret;
}

namespace
{
// The parameters of the GRIB and NetCDF tables by newbase id. The NetCDF table is the
// primary source since it has CF standard names, long names and units, the GRIB table
// supplements it with the parameters that only appear there.
std::map<long, const ParamChangeItem*> schemaParameters(const ParamChangeTable& ncTable,
                                                        const ParamChangeTable& gribTable)
{
  std::map<long, const ParamChangeItem*> params;
  for (const auto& item : ncTable)
  {
    long id = item.itsWantedParam.GetIdent();
    if (id > 0)
      params[id] = &item;
  }
  for (const auto& item : gribTable)
  {
    long id = item.itsWantedParam.GetIdent();
    if (id > 0)
      params.emplace(id, &item);  // only if not in the NetCDF table
  }
  return params;
}

void addSchemaProperty(Json::Value& property, long id, const ParamChangeItem& item)
{
  property["type"] = "number";
  property["x-fmi-id"] = static_cast<Json::Int64>(id);
  if (!item.itsLongName.empty())
    property["title"] = item.itsLongName;
  if (!item.itsStdName.empty())
    property["x-ogc-propertyName"] = item.itsStdName;
  if (!item.itsUnit.empty())
    property["x-ogc-unit"] = item.itsUnit;
}
}  // namespace

void CoveragesHandler::handleSchema(const Spine::HTTP::Request& /* theRequest */,
                                    Spine::HTTP::Response& theResponse,
                                    const std::string& collectionId)
{
  // The parameters of the producer, all configured parameters if the engines do not know it
  auto available = parameters(collectionId);

  if (available.empty() && !enabledProducer(*itsConfig, collectionId))
  {
    unknownCollection(collectionId, theResponse);
    return;
  }

  const auto params = schemaParameters(itsConfig->getParamChangeTable(false),  // NetCDF
                                       itsConfig->getParamChangeTable(true));  // GRIB

  Json::Value doc;
  doc["$schema"] = "https://json-schema.org/draft/2020-12/schema";
  doc["type"] = "object";
  auto &properties = doc["properties"];
  properties = Json::Value(Json::objectValue);

  for (const auto &entry : params)
  {
    const auto &item = *entry.second;
    string name = item.itsWantedParam.GetName().CharPtr();
    if (name.empty())
      continue;

    if (!available.empty())
    {
      auto pos = available.find(boost::algorithm::to_lower_copy(name));
      if (pos == available.end())
        continue;
      available.erase(pos);
    }
    addSchemaProperty(properties[name], entry.first, item);
  }

  // Parameters of the data without a GRIB or NetCDF mapping
  for (const auto& item : available)
  {
    const auto& info = item.second;
    auto& property = properties[info.name];
    property["type"] = "number";
    if (!info.description.empty())
      property["title"] = info.description;
    if (!info.unit.empty())
      property["x-ogc-unit"] = info.unit;
  }

  setJsonResponse(theResponse, doc);
}

// ----------------------------------------------------------------------
/*!
 * \brief The area and the size of a coverage before it is downloaded
 *
 * /coverages/collections/{id}/outline?bbox=..&crs=..&scale-size=..&datetime=..&properties=..
 * returns a GeoJSON Feature: the polygon (longitude and latitude) the output
 * grid covers, and the rectangle in the output CRS, the grid size, the number
 * of values and their size as 32 bit floats. As in the coverage requests, the
 * bbox gives the corners of the area in longitude and latitude, and the area
 * is the rectangle between them in the output CRS. Sizes not given by
 * scale-size are estimated from the native resolution.
 */
// ----------------------------------------------------------------------

namespace
{
// The OGR spatial reference of a crs parameter or a WKT, in longitude-latitude axis order
std::unique_ptr<OGRSpatialReference> spatialReference(const string& desc)
{
  const string d = (isCRS84(desc) ? "EPSG:4326" : plainCrs(desc));
  auto srs = std::make_unique<OGRSpatialReference>();
  if (srs->SetFromUserInput(d.c_str(),
                            OGRSpatialReference::SET_FROM_USER_INPUT_LIMITATIONS_get()) !=
      OGRERR_NONE)
    throw Fmi::Exception(BCP, "Unsupported crs '" + desc + "'")
        .addParameter("GDAL error", CPLGetLastErrorMsg());
  srs->SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
  return srs;
}

struct Transformation
{
  std::unique_ptr<OGRCoordinateTransformation> ct;
  bool apply(double& x, double& y) const { return ct && ct->Transform(1, &x, &y) != 0; }
};

Transformation transformation(const OGRSpatialReference& from, const OGRSpatialReference& to)
{
  Transformation t;
  CPLErrorReset();
  t.ct.reset(OGRCreateCoordinateTransformation(&from, &to));
  if (!t.ct)
    throw Fmi::Exception(BCP, "Failed to create a coordinate transformation")
        .addParameter("GDAL error", CPLGetLastErrorMsg());
  return t;
}

// Minutes of an ISO 8601 duration PTnM, PTnH or PnD, 0 if it is none of these
long durationMinutes(const string& d)
{
  try
  {
    if (d.size() > 3 && d.compare(0, 2, "PT") == 0 && d.back() == 'M')
      return std::stol(d.substr(2, d.size() - 3));
    if (d.size() > 3 && d.compare(0, 2, "PT") == 0 && d.back() == 'H')
      return 60 * std::stol(d.substr(2, d.size() - 3));
    if (d.size() > 2 && d[0] == 'P' && d.back() == 'D')
      return 1440 * std::stol(d.substr(1, d.size() - 2));
  }
  catch (...)
  {
  }
  return 0;
}

std::size_t countItems(const string& list)
{
  vector<string> parts;
  boost::split(parts, list, boost::is_any_of(","));
  return std::count_if(
      parts.begin(), parts.end(), [](const string& p) { return !boost::trim_copy(p).empty(); });
}

// The native grid of the extent, the first one of grid data
Json::Value nativeGrid(const Json::Value& ext)
{
  if (ext.isMember("x-smartmet-grid"))
    return ext["x-smartmet-grid"];
  if (ext["x-smartmet-grids"].isArray() && ext["x-smartmet-grids"].size() > 0)
    return ext["x-smartmet-grids"][0];
  return {};
}

// The output CRS: the crs option, the native grid, or longitude-latitude
std::unique_ptr<OGRSpatialReference> outputSpatialReference(const string& crs,
                                                            const Json::Value& native)
{
  if (!crs.empty())
    return spatialReference(crs);
  if (native["wkt"].isString() && !native["wkt"].asString().empty())
    return spatialReference(native["wkt"].asString());
  return spatialReference("EPSG:4326");
}

struct Rectangle
{
  double x1 = 0;
  double y1 = 0;
  double x2 = 0;
  double y2 = 0;
};

// The corners of the bbox option in the output CRS
Rectangle bboxRectangle(const string& bbox, const Transformation& forward)
{
  vector<string> parts;
  boost::split(parts, bbox, boost::is_any_of(","));
  if (parts.size() != 4)
    throw Fmi::Exception(BCP, "bbox must be minlon,minlat,maxlon,maxlat");
  Rectangle r;
  r.x1 = Fmi::stod(boost::trim_copy(parts[0]));
  r.y1 = Fmi::stod(boost::trim_copy(parts[1]));
  r.x2 = Fmi::stod(boost::trim_copy(parts[2]));
  r.y2 = Fmi::stod(boost::trim_copy(parts[3]));
  if (!forward.apply(r.x1, r.y1) || !forward.apply(r.x2, r.y2))
    throw Fmi::Exception(BCP, "The bbox cannot be expressed in the output crs");
  return r;
}

// The corners of the native grid in its own CRS
Rectangle cornerRectangle(const Json::Value& corners, const Transformation& forward)
{
  Rectangle r;
  r.x1 = corners["bottomleft"][0].asDouble();
  r.y1 = corners["bottomleft"][1].asDouble();
  r.x2 = corners["topright"][0].asDouble();
  r.y2 = corners["topright"][1].asDouble();
  if (!forward.apply(r.x1, r.y1) || !forward.apply(r.x2, r.y2))
    throw Fmi::Exception(BCP, "The native grid cannot be expressed in its own crs");
  return r;
}

// A point on an edge (0=south, 1=north, 2=west, 3=east) of a longitude-latitude box
void boxEdgePoint(const Json::Value& b, int edge, double f, double& lon, double& lat)
{
  // The box goes eastwards from its west edge: the east edge of a box across the antimeridian
  // is west of its west edge
  const double west = b[0].asDouble();
  const double east = (b[2].asDouble() < west ? b[2].asDouble() + 360 : b[2].asDouble());

  lon = west + f * (east - west);
  lat = b[1].asDouble() + f * (b[3].asDouble() - b[1].asDouble());
  if (edge == 0)
    lat = b[1].asDouble();
  else if (edge == 1)
    lat = b[3].asDouble();
  else if (edge == 2)
    lon = west;
  else
    lon = east;
}

// The extent of the native longitude-latitude box in the output CRS
Rectangle boxRectangle(const Json::Value& b, const Transformation& forward)
{
  Rectangle r;
  r.x1 = r.y1 = std::numeric_limits<double>::max();
  r.x2 = r.y2 = std::numeric_limits<double>::lowest();
  const int n = 32;
  for (int i = 0; i <= n; i++)
    for (int edge = 0; edge < 4; edge++)
    {
      double lon = 0;
      double lat = 0;
      boxEdgePoint(b, edge, static_cast<double>(i) / n, lon, lat);
      if (!forward.apply(lon, lat))
        continue;
      r.x1 = std::min(r.x1, lon);
      r.y1 = std::min(r.y1, lat);
      r.x2 = std::max(r.x2, lon);
      r.y2 = std::max(r.y2, lat);
    }
  if (r.x1 > r.x2)
    throw Fmi::Exception(BCP, "The area cannot be expressed in the output crs");
  return r;
}

// The rectangle in the output CRS: the bbox, the native grid, or the extent of the native area
Rectangle outputRectangle(const string& bbox,
                          const string& crs,
                          const Json::Value& ext,
                          const Json::Value& native,
                          const OGRSpatialReference& target,
                          const Transformation& forward)
{
  Rectangle r;
  if (!bbox.empty())
    r = bboxRectangle(bbox, forward);
  else if (crs.empty() && native["corners"].isObject())
    r = cornerRectangle(native["corners"], forward);
  else
    r = boxRectangle(ext["spatial"]["bbox"][0], forward);

  // A global longitude-latitude grid has its corners at 0 and 359.9 (= -0.1) degrees
  if (target.IsGeographic() && bbox.empty() && r.x2 <= r.x1)
    r.x2 += 360;
  if (r.x1 > r.x2)
    std::swap(r.x1, r.x2);
  if (r.y1 > r.y2)
    std::swap(r.y1, r.y2);
  return r;
}

// A point on the boundary of the rectangle, counterclockwise from the bottom left corner
void rectangleEdgePoint(const Rectangle& r, int edge, double f, double& x, double& y)
{
  switch (edge)
  {
    case 0:
      x = r.x1 + f * (r.x2 - r.x1);
      y = r.y1;
      break;
    case 1:
      x = r.x2;
      y = r.y1 + f * (r.y2 - r.y1);
      break;
    case 2:
      x = r.x2 - f * (r.x2 - r.x1);
      y = r.y2;
      break;
    default:
      x = r.x1;
      y = r.y2 - f * (r.y2 - r.y1);
  }
}

// The extent of a rectangle of another CRS in longitude and latitude, west > east if it
// crosses the antimeridian
Rectangle geographicExtent(const Rectangle& r, const Transformation& toLonLat)
{
  Rectangle ret;
  double previous = 0;
  double first = 0;
  bool empty = true;
  const int n = 32;
  for (int edge = 0; edge < 4; edge++)
    for (int i = 0; i <= n; i++)
    {
      double x = 0;
      double y = 0;
      rectangleEdgePoint(r, edge, static_cast<double>(i) / n, x, y);
      if (!toLonLat.apply(x, y))
        throw Fmi::Exception(BCP, "The area cannot be expressed in longitude and latitude");

      if (empty)
      {
        ret = Rectangle{x, y, x, y};
        first = x;
        empty = false;
      }
      else
      {
        // Continuous longitudes along the boundary
        x += 360 * std::round((previous - x) / 360);
        ret.x1 = std::min(ret.x1, x);
        ret.y1 = std::min(ret.y1, y);
        ret.x2 = std::max(ret.x2, x);
        ret.y2 = std::max(ret.y2, y);
      }
      previous = x;
    }

  // The boundary goes around the globe if there is a pole inside it
  if (std::abs(previous - first) > 180)
  {
    if (ret.y1 + ret.y2 > 0)
      return Rectangle{-180, ret.y1, 180, 90};
    return Rectangle{-180, -90, 180, ret.y2};
  }

  if (ret.x2 - ret.x1 >= 360)
    return Rectangle{-180, ret.y1, 180, ret.y2};
  const auto normalized = [](double lon) { return lon - 360 * std::floor((lon + 180) / 360); };
  if (ret.x1 < -180 || ret.x2 > 180)
  {
    ret.x1 = normalized(ret.x1);
    ret.x2 = normalized(ret.x2);
  }
  return ret;
}

// The extent of a rectangle of another CRS in the projected output CRS
Rectangle projectedExtent(const Rectangle& r, const Transformation& toOutput)
{
  Rectangle ret;
  ret.x1 = ret.y1 = std::numeric_limits<double>::max();
  ret.x2 = ret.y2 = std::numeric_limits<double>::lowest();
  const int n = 32;
  for (int edge = 0; edge < 4; edge++)
    for (int i = 0; i <= n; i++)
    {
      double x = 0;
      double y = 0;
      rectangleEdgePoint(r, edge, static_cast<double>(i) / n, x, y);
      if (!toOutput.apply(x, y))
        throw Fmi::Exception(BCP, "The area cannot be expressed in the output crs");
      ret.x1 = std::min(ret.x1, x);
      ret.y1 = std::min(ret.y1, y);
      ret.x2 = std::max(ret.x2, x);
      ret.y2 = std::max(ret.y2, y);
    }
  return ret;
}

// Whether the coordinates of the CRS are given latitude or northing first
bool northingFirst(const OGRSpatialReference& srs)
{
  return (srs.EPSGTreatsAsLatLong() != 0 || srs.EPSGTreatsAsNorthingEasting() != 0);
}

// ----------------------------------------------------------------------
/*!
 * \brief Longitude-latitude corners of an area given in the CRS of bbox-crs or subset-crs
 *
 * The coordinates of a bbox are in the axis order of its CRS, those of the subset axes are
 * already easting first. The data is cut to the rectangle between the corners in the output
 * CRS, hence the corners are those of the rectangle in the output CRS containing the area.
 */
// ----------------------------------------------------------------------

string lonLatBBox(const string& bbox,
                  const string& crs,
                  const SpatialSubset& spatial,
                  const OGRSpatialReference& target)
{
  const auto source = spatialReference(crs);
  if (spatial.given() && spatial.geographic != (source->IsGeographic() != 0))
    throw Fmi::Exception(BCP,
                         source->IsGeographic() != 0
                             ? "The subset axes of a geographic subset-crs are Lat and Lon"
                             : "The subset axes of a projected subset-crs are E and N");

  vector<string> parts;
  boost::split(parts, bbox, boost::is_any_of(","));
  if (parts.size() != 4)
    throw Fmi::Exception(BCP, "bbox must have four coordinates");
  vector<double> v;
  for (const auto& part : parts)
    v.push_back(Fmi::stod(boost::trim_copy(part)));
  if (!spatial.given() && northingFirst(*source))
  {
    std::swap(v[0], v[1]);
    std::swap(v[2], v[3]);
  }

  Rectangle r{v[0], v[1], v[2], v[3]};
  const auto lonlat = spatialReference("EPSG:4326");
  const auto sourceToLonLat = transformation(*source, *lonlat);

  if (source->IsGeographic() != 0)
  {
    // As a bbox in longitude and latitude
    if (!sourceToLonLat.apply(r.x1, r.y1) || !sourceToLonLat.apply(r.x2, r.y2))
      throw Fmi::Exception(BCP, "The area cannot be expressed in longitude and latitude");
  }
  else
  {
    if (r.x1 >= r.x2 || r.y1 >= r.y2)
      throw Fmi::Exception(BCP, "The first corner of the area must be its lower left corner");

    if (target.IsGeographic() != 0)
      r = geographicExtent(r, sourceToLonLat);
    else
    {
      if (source->IsSame(&target) == 0)
        r = projectedExtent(r, transformation(*source, target));
      const auto targetToLonLat = transformation(target, *lonlat);
      if (!targetToLonLat.apply(r.x1, r.y1) || !targetToLonLat.apply(r.x2, r.y2))
        throw Fmi::Exception(BCP, "The area cannot be expressed in longitude and latitude");
    }
  }
  return fmt::format("{},{},{},{}", r.x1, r.y1, r.x2, r.y2);
}

// ----------------------------------------------------------------------
/*!
 * \brief The options resolution, width and height of OGC API - Coverages
 *
 * They replace the options scale-size, scale-factor and scale-axes of the older drafts.
 */
// ----------------------------------------------------------------------

struct Scaling
{
  std::optional<int> width;
  std::optional<int> height;
  std::optional<double> xResolution;  // In the units of the output CRS
  std::optional<double> yResolution;
  std::optional<long> minutes;  // Time resolution
  string geographicAxis;        // An axis name valid only for a geographic output CRS
  string projectedAxis;         // An axis name valid only for a projected output CRS

  bool spatial() const { return width || height || xResolution || yResolution; }
};

// The number of cells along an axis
int parseCellCount(const string& name, const string& value)
{
  const string v = boost::trim_copy(value);
  const bool digits = (!v.empty() && v.find_first_not_of("0123456789") == string::npos);
  const long count = (digits && v.size() < 10 ? std::stol(v) : 0);
  if (count < 2)
    throw Fmi::Exception(BCP, "Option " + name + " must be an integer of at least 2")
        .addParameter("Value", value);
  return static_cast<int>(count);
}

// The minutes of an ISO 8601 duration
long parseTimeResolution(const string& value)
{
  const string v = boost::trim_copy_if(value, boost::is_any_of("\" "));

  // The length of years and months varies
  const auto date = v.substr(0, v.find('T'));
  const bool calendar = (date.find_first_of("YM") != string::npos);

  if (!calendar && !v.empty() && v[0] == 'P')
  {
    const auto duration = Fmi::TimeParser::try_parse_iso_duration(v);
    if (!duration.is_not_a_date_time())
    {
      const auto seconds = duration.total_seconds();
      if (seconds > 0 && seconds % 60 == 0)
        return seconds / 60;
    }
  }
  throw Fmi::Exception(BCP,
                       "The time resolution must be a positive ISO 8601 duration of full minutes, "
                       "for example PT3H or P1D")
      .addParameter("Value", value);
}

double parseSpatialResolution(const string& axis, const string& value)
{
  double ret = 0;
  try
  {
    ret = Fmi::stod(value);
  }
  catch (...)
  {
    ret = 0;
  }
  if (!std::isfinite(ret) || ret <= 0)
    throw Fmi::Exception(BCP, "The resolution of axis " + axis + " must be a positive number")
        .addParameter("Value", value);
  return ret;
}

// Parse one axis of the resolution option: name(value), an empty value is the native resolution
void parseResolutionAxis(const string& definition, std::set<string>& axes, Scaling& scaling)
{
  const auto open = definition.find('(');
  if (open == string::npos || definition.back() != ')')
    throw Fmi::Exception(BCP, "Invalid resolution syntax, expected axis(value): " + definition);

  const string name = boost::trim_copy(definition.substr(0, open));
  const string axis = Fmi::ascii_tolower_copy(name);
  const string value = boost::trim_copy(definition.substr(open + 1, definition.size() - open - 2));

  const bool isX = (axis == "lon" || axis == "long" || axis == "e" || axis == "x");
  const bool isY = (axis == "lat" || axis == "n" || axis == "y");
  if (!isX && !isY && axis != "time")
    throw Fmi::Exception(BCP, "Unsupported resolution axis: " + name);

  if (!axes.insert(isX ? "x" : (isY ? "y" : "time")).second)
    throw Fmi::Exception(BCP, "Resolution axis given more than once: " + name);

  if (axis == "lon" || axis == "long" || axis == "lat")
    scaling.geographicAxis = name;
  else if (axis == "e" || axis == "n")
    scaling.projectedAxis = name;

  if (value.empty())
    return;
  if (isX)
    scaling.xResolution = parseSpatialResolution(name, value);
  else if (isY)
    scaling.yResolution = parseSpatialResolution(name, value);
  else
    scaling.minutes = parseTimeResolution(value);
}

// The older names of the options cannot be mixed with the current ones
void checkScalingNames(const Spine::HTTP::Request& req, const Scaling& scaling)
{
  string given;
  for (const char* name : {"resolution", "width", "height"})
    if (given.empty() && !req.getParameterList(name).empty())
      given = name;
  if (given.empty())
    return;

  for (const char* name :
       {"scale-size", "scale-factor", "scale-axes", "gridsize", "gridresolution", "gridstep"})
    if (!req.getParameterList(name).empty())
      throw Fmi::Exception(
          BCP, fmt::format("Cannot specify {} and {} simultaneously", given, name));

  if (scaling.minutes)
    for (const char* name : {"timestep", "timesteps"})
      if (req.getParameter(name))
        throw Fmi::Exception(
            BCP, fmt::format("Cannot specify resolution of time and {} simultaneously", name));
}

Scaling parseScaling(const Spine::HTTP::Request& req)
{
  Scaling scaling;
  std::set<string> axes;
  for (const auto& resolution : req.getParameterList("resolution"))
  {
    // Empty: the native resolution of all the axes
    if (boost::trim_copy(resolution).empty())
      continue;
    vector<string> definitions;
    boost::split(definitions, resolution, boost::is_any_of(","));
    for (const auto& definition : definitions)
      parseResolutionAxis(boost::trim_copy(definition), axes, scaling);
  }

  const auto width = req.getParameter("width");
  const auto height = req.getParameter("height");
  if (width)
    scaling.width = parseCellCount("width", *width);
  if (height)
    scaling.height = parseCellCount("height", *height);

  if (width && axes.count("x") > 0)
    throw Fmi::Exception(BCP, "Cannot specify width and the resolution of the same axis");
  if (height && axes.count("y") > 0)
    throw Fmi::Exception(BCP, "Cannot specify height and the resolution of the same axis");

  checkScalingNames(req, scaling);
  return scaling;
}

// The axis names must be those of the output CRS
void checkResolutionAxes(const Scaling& scaling, const OGRSpatialReference& target)
{
  const bool geographic = (target.IsGeographic() != 0);
  const auto& wrong = (geographic ? scaling.projectedAxis : scaling.geographicAxis);
  if (!wrong.empty())
    throw Fmi::Exception(BCP,
                         fmt::format("Resolution axis {} is not an axis of the output CRS, its axes "
                                     "are {}",
                                     wrong,
                                     geographic ? "Lat and Lon" : "E and N"));
}

// The rectangle of the native grid in its own CRS
Rectangle nativeRectangle(const Json::Value& native)
{
  if (!native["corners"].isObject() || !native["wkt"].isString())
    throw Fmi::Exception(BCP, "The native grid of the collection is not known");
  const auto srs = spatialReference(native["wkt"].asString());
  const auto lonlat = spatialReference("EPSG:4326");
  auto r = cornerRectangle(native["corners"], transformation(*lonlat, *srs));
  // A global longitude-latitude grid has its corners at 0 and 359.9 (= -0.1) degrees
  if (srs->IsGeographic() != 0 && r.x2 <= r.x1)
    r.x2 += 360;
  if (r.y1 > r.y2)
    std::swap(r.y1, r.y2);
  return r;
}

// The rectangle of the coverage in the output CRS before scaling
Rectangle coverageRectangle(const string& bbox,
                            bool bboxIsRectangle,
                            bool nativeCrs,
                            const Json::Value& native,
                            const OGRSpatialReference& target)
{
  const auto lonlat = spatialReference("EPSG:4326");
  const bool regular = (target.IsGeographic() != 0 && target.IsDerivedGeographic() == 0);

  if (bbox.empty())
  {
    const auto r = nativeRectangle(native);
    if (nativeCrs)
      return r;
    const auto srs = spatialReference(native["wkt"].asString());
    if (target.IsGeographic() == 0)
      return projectedExtent(r, transformation(*srs, target));
    auto ret = geographicExtent(r, transformation(*srs, target));
    if (ret.x2 <= ret.x1)
      ret.x2 += 360;
    return ret;
  }

  const auto forward = transformation(*lonlat, target);
  auto r = bboxRectangle(bbox, forward);
  if (regular && r.x2 <= r.x1)
    r.x2 += 360;
  if (regular || bboxIsRectangle)
    return r;

  // The rectangle containing the longitude-latitude box
  const auto corners = bboxRectangle(bbox, transformation(*lonlat, *lonlat));
  Json::Value box(Json::arrayValue);
  for (double v : {corners.x1, corners.y1, corners.x2, corners.y2})
    box.append(v);
  return boxRectangle(box, forward);
}

// The native cell size in the units of the output CRS, exact if the output CRS is the native one
std::pair<double, double> nativeCellSize(const Json::Value& native,
                                         const OGRSpatialReference& target)
{
  const auto r = nativeRectangle(native);
  const auto srs = spatialReference(native["wkt"].asString());
  double dx = (r.x2 - r.x1) / std::max(1, native["width"].asInt() - 1);
  double dy = (r.y2 - r.y1) / std::max(1, native["height"].asInt() - 1);

  // Metres, 111.32 km for a degree
  const auto unit = [](const OGRSpatialReference& s)
  { return (s.IsGeographic() != 0 ? 111320.0 : s.GetLinearUnits()); };
  const double factor = unit(*srs) / unit(target);
  return {dx * factor, dy * factor};
}

// The cells of an axis: given, by the given resolution, or by the native resolution. The end of
// the axis is moved to the last cell to get exactly the given resolution.
int scaledCells(const std::optional<int>& cells,
                const std::optional<double>& resolution,
                double nativeResolution,
                double start,
                double& end)
{
  if (cells)
    return *cells;

  // The tolerance is for rounding errors in the coordinates of the area
  const double tolerance = 1e-6;
  const double n = (resolution ? std::floor((end - start) / *resolution + tolerance)
                               : std::round((end - start) / nativeResolution)) +
                   1;
  if (!(n >= 2))
    throw Fmi::Exception(BCP, "The resolution is too coarse for the area, at least 2x2 cells "
                              "are required");
  if (n > std::numeric_limits<int>::max())
    throw Fmi::Exception(BCP, "The resolution is too fine for the area");
  if (resolution)
    end = start + (n - 1) * *resolution;
  return static_cast<int>(n);
}

struct ScaledGrid
{
  Rectangle area;
  int width = 0;
  int height = 0;
};

ScaledGrid scaledGrid(const Scaling& scaling,
                      const Rectangle& area,
                      const Json::Value& native,
                      const OGRSpatialReference& target)
{
  ScaledGrid grid;
  grid.area = area;

  // The native resolution is needed only for an axis which is not scaled
  std::pair<double, double> cell{0, 0};
  if (!(scaling.width || scaling.xResolution) || !(scaling.height || scaling.yResolution))
    cell = nativeCellSize(native, target);

  grid.width =
      scaledCells(scaling.width, scaling.xResolution, cell.first, area.x1, grid.area.x2);
  grid.height =
      scaledCells(scaling.height, scaling.yResolution, cell.second, area.y1, grid.area.y2);
  return grid;
}

// The options of the time resolution. The times start from the first time of the data
// unless a start is given.
void setTimeResolution(Spine::HTTP::Request& dlReq, long minutes, const Json::Value& temporal)
{
  const auto start = dlReq.getParameter("starttime");
  const auto end = dlReq.getParameter("endtime");
  if (dlReq.getParameter("timesteps") || (start && end && *start == *end))
    throw Fmi::Exception(BCP, "Cannot specify the resolution of time for a single time");

  const auto& interval = temporal["interval"][0];
  if (interval.isArray() && interval.size() == 2)
  {
    if (!start)
      dlReq.setParameter("starttime", interval[0].asString());
    if (!end)
      dlReq.setParameter("endtime", interval[1].asString());
  }
  dlReq.setParameter("timestep", Fmi::to_string(minutes));
}

// Rounded coordinate: the last digits differ between PROJ versions
string headerCoordinate(double value, double precision)
{
  return fmt::format("{}", std::round(value * precision) / precision + 0.0);
}

// Set the Content-Crs and Content-Bbox headers from the output grid. A projected CRS without
// an EPSG code has no URI to give in Content-Crs, and without the header the bbox would be
// taken as longitudes and latitudes. Hence neither of them is set then.
void setAreaHeaders(Spine::HTTP::Response& theResponse, const DataStreamer::GridCorners& corners)
{
  if (corners.wkt.empty())
    return;

  OGRSpatialReference srs;
  if (srs.importFromWkt(corners.wkt.c_str()) != OGRERR_NONE)
    return;

  double x1 = corners.first.X();
  double x2 = corners.last.X();
  if (corners.stepX < 0)
    std::swap(x1, x2);
  double y1 = std::min(corners.first.Y(), corners.last.Y());
  double y2 = std::max(corners.first.Y(), corners.last.Y());

  if (srs.IsGeographic() != 0)
  {
    // The box goes eastwards from its west edge, west > east if it crosses the antimeridian
    if (std::abs(x2 - x1) >= 360)
    {
      x1 = -180;
      x2 = 180;
    }
    if (x1 > 180)
      x1 -= 360;
    if (x2 > 180)
      x2 -= 360;
    const double p = 1e7;
    theResponse.setHeader("Content-Crs", "http://www.opengis.net/def/crs/OGC/1.3/CRS84");
    theResponse.setHeader("Content-Bbox",
                          headerCoordinate(x1, p) + "," + headerCoordinate(y1, p) + "," +
                              headerCoordinate(x2, p) + "," + headerCoordinate(y2, p));
    return;
  }

  srs.AutoIdentifyEPSG();
  const char* authority = srs.GetAuthorityName(nullptr);
  const char* code = srs.GetAuthorityCode(nullptr);
  if (authority == nullptr || code == nullptr || !boost::iequals(authority, "EPSG"))
    return;

  // The axis order is that of the EPSG definition
  OGRSpatialReference epsg;
  if (epsg.importFromEPSG(Fmi::stoi(code)) != OGRERR_NONE)
    return;
  if (northingFirst(epsg))
  {
    std::swap(x1, y1);
    std::swap(x2, y2);
  }
  const double p = 1e3;
  theResponse.setHeader("Content-Crs",
                        string("http://www.opengis.net/def/crs/EPSG/0/") + code);
  theResponse.setHeader("Content-Bbox",
                        headerCoordinate(x1, p) + "," + headerCoordinate(y1, p) + "," +
                            headerCoordinate(x2, p) + "," + headerCoordinate(y2, p));
}

// The area and the times of the coverage, which the response headers must give
void setExtentHeaders(Spine::HTTP::Response& theResponse, const DataStreamer& streamer)
{
  if (streamer.outputCorners())
    setAreaHeaders(theResponse, *streamer.outputCorners());

  const auto times = streamer.outputTimes();
  if (times)
    theResponse.setHeader("Content-Datetime",
                          times->first == times->second
                              ? isoTime(times->first)
                              : isoTime(times->first) + "/" + isoTime(times->second));
}

// The outline of the rectangle in longitude and latitude
Json::Value outlineRing(const Rectangle& r, const Transformation& inverse)
{
  Json::Value ring(Json::arrayValue);
  const int n = 32;
  for (int edge = 0; edge < 4; edge++)
    for (int i = 0; i < n; i++)
    {
      double x = 0;
      double y = 0;
      rectangleEdgePoint(r, edge, static_cast<double>(i) / n, x, y);
      if (!inverse.apply(x, y))
        continue;
      // Rounded to 1e-7: the last digits differ between PROJ versions
      Json::Value point(Json::arrayValue);
      point.append(std::round(x * 1e7) / 1e7);
      point.append(std::round(y * 1e7) / 1e7);
      ring.append(point);
    }
  if (ring.size() > 0)
    ring.append(ring[0]);
  return ring;
}

// The size of the grid: given, the native one, or estimated from the native resolution
Json::Value outputGridSize(const string& scaleSize,
                           bool nativeArea,
                           const Json::Value& native,
                           const OGRSpatialReference& target,
                           const Rectangle& r)
{
  Json::Value grid;
  if (!scaleSize.empty())
  {
    vector<string> sizes;
    // A named string: boost::split of Boost 1.69 takes no temporaries
    const string parsed = parseScaleSize(scaleSize);
    boost::split(sizes, parsed, boost::is_any_of(","));
    if (sizes.size() == 2)
    {
      grid["width"] = Fmi::stoi(sizes[0]);
      grid["height"] = Fmi::stoi(sizes[1]);
      grid["estimated"] = false;
    }
    return grid;
  }
  if (nativeArea && native.isMember("width"))
  {
    grid["width"] = native["width"];
    grid["height"] = native["height"];
    grid["estimated"] = false;
    return grid;
  }
  if (!native["resolution_km"].isArray())
    return grid;

  // Kilometres to the units of the output CRS
  const double km = native["resolution_km"][0].asDouble();
  const double unit = (target.IsGeographic() ? 111.32 : target.GetLinearUnits() / 1000.0);
  if (km > 0 && unit > 0)
  {
    const double step = km / unit;
    grid["width"] = std::max(1, static_cast<int>(std::lround((r.x2 - r.x1) / step)) + 1);
    grid["height"] = std::max(1, static_cast<int>(std::lround((r.y2 - r.y1) / step)) + 1);
    grid["estimated"] = true;
  }
  return grid;
}

// The number of times in a datetime interval within the temporal extent, none if unknown
std::optional<std::size_t> intervalTimes(const Json::Value& temporal,
                                         const string& datetime,
                                         std::size_t slash,
                                         long step,
                                         bool aligned = false)
{
  try
  {
    const auto& interval = temporal["interval"][0];
    auto t1 = datetime.substr(0, slash);
    auto t2 = datetime.substr(slash + 1);
    if (t1 == ".." || t1.empty())
      t1 = interval[0].asString();
    if (t2 == ".." || t2.empty())
      t2 = interval[1].asString();
    const auto start =
        std::max(Fmi::TimeParser::parse(t1), Fmi::TimeParser::parse(interval[0].asString()));
    const auto end =
        std::min(Fmi::TimeParser::parse(t2), Fmi::TimeParser::parse(interval[1].asString()));
    // A requested time step runs from midnight, the times of the data from the first one
    long minutes = (end - start).total_seconds() / 60;
    if (aligned && 1440 % step == 0)
    {
      const long past = (start.time_of_day().total_seconds() / 60) % step;
      if (past > 0)
        minutes -= step - past;
    }
    return (minutes < 0 ? 0 : static_cast<std::size_t>(minutes / step) + 1);
  }
  catch (...)
  {
    return {};
  }
}

// The number of times the datetime option selects. The count of the whole data stays as
// an upper limit if it cannot be calculated.
std::size_t timeCount(const Json::Value& temporal,
                      const string& datetime,
                      const std::optional<long>& resolution)
{
  const std::size_t all = temporal["grid"]["cellsCount"].asUInt64();
  if (resolution)
  {
    const string times = (datetime.empty() ? "../.." : datetime);
    const auto pos = times.find('/');
    if (pos == string::npos)
      throw Fmi::Exception(BCP, "Cannot specify the resolution of time for a single time");
    return intervalTimes(temporal, times, pos, *resolution, true).value_or(all);
  }
  if (datetime.empty())
    return all;
  const auto slash = datetime.find('/');
  if (slash == string::npos)
    return 1;
  const long step = durationMinutes(temporal["grid"]["resolution"].asString());
  if (step <= 0)
    return all;
  return intervalTimes(temporal, datetime, slash, step).value_or(all);
}

// Whether the time is one of the times of the temporal extent, true if it cannot be told
bool isDataTime(const Json::Value& temporal, const Fmi::DateTime& t)
{
  try
  {
    const auto& coordinates = temporal["grid"]["coordinates"];
    if (coordinates.isArray())
    {
      for (const auto& c : coordinates)
        if (Fmi::TimeParser::parse(c.asString()) == t)
          return true;
      return false;
    }
    const auto& interval = temporal["interval"][0];
    const long step = durationMinutes(temporal["grid"]["resolution"].asString());
    if (!interval.isArray() || step <= 0)
      return true;
    const auto start = Fmi::TimeParser::parse(interval[0].asString());
    const auto end = Fmi::TimeParser::parse(interval[1].asString());
    if (t < start || t > end)
      return false;
    return ((t - start).total_seconds() % (60 * step)) == 0;
  }
  catch (...)
  {
    return true;
  }
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief The native grid of the data source of a coverage request
 */
// ----------------------------------------------------------------------

Json::Value CoveragesHandler::sourceGrid(const std::string& collectionId,
                                         const std::string& source,
                                         const std::string& params) const
{
  const auto ext = sourceExtent(collectionId, source);
  const auto& grids = ext["x-smartmet-grids"];
  if (grids.size() <= 1)
    return nativeGrid(ext);

  // The geometry is the third part of the name of a grid parameter
  std::set<string> geometries;
  vector<string> names;
  boost::split(names, params, boost::is_any_of(","));
  for (const auto& name : names)
  {
    vector<string> parts;
    boost::split(parts, name, boost::is_any_of(":"));
    geometries.insert(parts.size() > 2 ? parts[2] : "");
  }
  if (geometries.size() == 1)
    for (const auto& grid : grids)
      if (grid["geometry"].asString() == *geometries.begin())
        return grid;

  throw Fmi::Exception(BCP,
                       "The collection has several grids, the requested one cannot be determined "
                       "from the properties. Specify the crs option, and both width and height if "
                       "the grid is scaled");
}

// ----------------------------------------------------------------------
/*!
 * \brief The extent of the data source of a coverage request
 */
// ----------------------------------------------------------------------

Json::Value CoveragesHandler::sourceExtent(const std::string& collectionId,
                                           const std::string& source) const
{
  if (source == "querydata")
    return extent(collectionId);
  if (itsGridEngine != nullptr && itsGridEngine->isEnabled())
    return gridExtent(itsGridEngine->getEngineMetadata(collectionId.c_str()));
  return {};
}

void CoveragesHandler::handleOutline(const Spine::HTTP::Request& theRequest,
                                     Spine::HTTP::Response& theResponse,
                                     const std::string& collectionId)
{
  try
  {
    const auto ext = extent(collectionId);
    if (!ext.isObject())
    {
      setProblemResponse(theResponse,
                         Spine::HTTP::Status::not_found,
                         "Not Found",
                         "No metadata for collection '" + collectionId + "'");
      return;
    }

    const auto native = nativeGrid(ext);
    const auto crs = Spine::optional_string(theRequest.getParameter("crs"), "");
    const auto target = outputSpatialReference(crs, native);
    auto lonlat = spatialReference("EPSG:4326");
    const auto forward = transformation(*lonlat, *target);
    const auto inverse = transformation(*target, *lonlat);

    auto bbox = Spine::optional_string(theRequest.getParameter("bbox"), "");
    bool bboxIsRectangle = false;
    const auto bboxCrs = Spine::optional_string(theRequest.getParameter("bbox-crs"), "");
    if (!bbox.empty() && !bboxCrs.empty() && !isCRS84(bboxCrs))
    {
      bbox = lonLatBBox(bbox, bboxCrs, SpatialSubset(), *target);
      bboxIsRectangle =
          (target->IsGeographic() == 0 && spatialReference(bboxCrs)->IsGeographic() == 0);
    }
    auto r = outputRectangle(bbox, crs, ext, native, *target, forward);

    const auto scaleSize = Spine::optional_string(theRequest.getParameter("scale-size"), "");
    auto grid = outputGridSize(scaleSize, crs.empty() && bbox.empty(), native, *target, r);

    const auto scaling = parseScaling(theRequest);
    checkResolutionAxes(scaling, *target);
    if (scaling.spatial())
    {
      const auto area = coverageRectangle(bbox, bboxIsRectangle, crs.empty(), native, *target);
      const auto scaled = scaledGrid(scaling, area, native, *target);
      if (scaling.xResolution || scaling.yResolution)
        r = scaled.area;
      grid["width"] = scaled.width;
      grid["height"] = scaled.height;
      grid["estimated"] = false;
    }

    // The number of times, parameters and levels
    const auto datetime = Spine::optional_string(theRequest.getParameter("datetime"), "");
    const std::size_t times = timeCount(ext["temporal"], datetime, scaling.minutes);
    const auto properties = Spine::optional_string(theRequest.getParameter("properties"), "");
    const std::size_t params =
        (properties.empty() ? parameters(collectionId).size() : countItems(properties));
    const auto levelsOption = Spine::optional_string(theRequest.getParameter("levels"), "");
    const std::size_t levels =
        (levelsOption.empty()
             ? std::max<std::size_t>(1, ext["vertical"]["grid"]["coordinates"].size())
             : countItems(levelsOption));

    Json::Value doc;
    doc["type"] = "Feature";
    doc["geometry"]["type"] = "Polygon";
    doc["geometry"]["coordinates"].append(outlineRing(r, inverse));
    auto& props = doc["properties"];
    if (!crs.empty())
      props["crs"] = crs;
    else
      props["crs"] = (native.isMember("wkt") ? "native" : "EPSG:4326");
    for (double v : {r.x1, r.y1, r.x2, r.y2})
      props["bbox"].append(std::round(v * 1e7) / 1e7);
    props["times"] = static_cast<Json::UInt64>(times);
    props["parameters"] = static_cast<Json::UInt64>(params);
    props["levels"] = static_cast<Json::UInt64>(levels);
    if (grid.isObject())
    {
      props["grid"] = grid;
      const double values = grid["width"].asDouble() * grid["height"].asDouble() *
                            static_cast<double>(times * params * levels);
      props["values"] = values;
      props["bytes"] = values * 4;
    }
    setJsonResponse(theResponse, doc);
    theResponse.setHeader("Content-Type", "application/geo+json");
  }
  catch (...)
  {
    // The request handler answers with problem details
    throw Fmi::Exception::Trace(BCP, "Outline request failed");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Coverage data retrieval
 *
 *        Translates OGC API Coverages parameters to the download
 *        plugin's internal format and delegates to createStreamer().
 *
 *        Supported parameters:
 *          properties  → field/parameter selection
 *          bbox        → spatial subsetting (same format)
 *          bbox-crs    → CRS of the bbox
 *          subset-crs  → CRS of the spatial axes of the subset
 *          datetime    → temporal subsetting (ISO 8601 range)
 *          subset      → n-dimensional subsetting (axis ranges)
 *          width, height → the number of cells
 *          resolution  → cell size in the units of the output CRS, time step
 *          scale-size  → grid resampling to target cell count
 *          scale-factor → grid stepping (uniform downsampling)
 *          scale-axes  → per-axis resolution
 *          crs         → output CRS (EPSG codes or OGC URIs)
 *          f           → output format (MIME type or short name)
 */
// ----------------------------------------------------------------------

void CoveragesHandler::handleCoverage(const Spine::HTTP::Request &theRequest,
                                      Spine::HTTP::Response &theResponse,
                                      const std::string &collectionId)
{
  try
  {
    // Translate OGC parameters to download-equivalent request
    SpatialSubset spatial;
    auto dlReq = translateRequest(theRequest, collectionId, spatial);

    // Querydata is available only for the producers enabled in the configuration
    if (Spine::optional_string(dlReq.getParameter("source"), "querydata") == "querydata" &&
        !enabledProducer(*itsConfig, collectionId))
    {
      unknownCollection(collectionId, theResponse);
      return;
    }

    // The options disabled for the querydata producer are ignored
    const auto &producers = itsConfig->getProducers();
    const auto pos = producers.find(collectionId);
    if (pos != producers.end() &&
        Spine::optional_string(dlReq.getParameter("source"), "querydata") == "querydata")
      removeDisabledParameters(dlReq, pos->second);

    // Longitude-latitude corners for an area given in another CRS
    bool projectedRectangle = false;
    const auto bbox = dlReq.getParameter("bbox");
    const auto areaCrs = Spine::optional_string(
        theRequest.getParameter(spatial.given() ? "subset-crs" : "bbox-crs"), "");
    if (bbox && spatial.projected && areaCrs.empty())
      throw Fmi::Exception(BCP, "Subset axes E and N require the subset-crs option");
    const auto source = Spine::optional_string(dlReq.getParameter("source"), "");
    const auto params = Spine::optional_string(dlReq.getParameter("param"), "");
    const auto crs = (dlReq.getParameter("projection")
                          ? Spine::optional_string(theRequest.getParameter("crs"), "")
                          : string());
    if (bbox && !areaCrs.empty() && !isCRS84(areaCrs))
    {
      const auto native =
          (crs.empty() ? sourceGrid(collectionId, source, params) : Json::Value());
      const auto target = outputSpatialReference(crs, native);
      dlReq.setParameter("bbox", lonLatBBox(*bbox, areaCrs, spatial, *target));
      // An area in a geographic CRS remains a longitude-latitude box
      projectedRectangle =
          (target->IsGeographic() == 0 && spatialReference(areaCrs)->IsGeographic() == 0);
    }

    // Options disabled for the producer are ignored by their download names
    auto scaling = parseScaling(theRequest);
    if (pos != producers.end() && source == "querydata")
    {
      const auto& names = pos->second.disabledReqParams;
      const auto disabled = [&names](const char* name) { return names.count(name) > 0; };
      if (disabled("gridsize"))
        scaling.width = scaling.height = std::nullopt;
      if (disabled("gridresolution"))
        scaling.xResolution = scaling.yResolution = std::nullopt;
      if (disabled("timestep"))
        scaling.minutes = std::nullopt;
    }

    if (scaling.minutes)
      setTimeResolution(dlReq, *scaling.minutes, sourceExtent(collectionId, source)["temporal"]);

    if (scaling.width && scaling.height)
      dlReq.setParameter("gridsize", fmt::format("{},{}", *scaling.width, *scaling.height));
    else if (scaling.spatial() || !scaling.geographicAxis.empty() || !scaling.projectedAxis.empty())
    {
      if (scaling.spatial() && dlReq.getParameter("gridcenter"))
        throw Fmi::Exception(BCP, "Both width and height are required with gridcenter");

      const auto native = sourceGrid(collectionId, source, params);
      const auto target = outputSpatialReference(crs, native);
      checkResolutionAxes(scaling, *target);
      if (scaling.spatial())
      {
        const auto area =
            coverageRectangle(Spine::optional_string(dlReq.getParameter("bbox"), ""),
                              projectedRectangle,
                              crs.empty(),
                              native,
                              *target);
        const auto grid = scaledGrid(scaling, area, native, *target);
        dlReq.setParameter("gridsize", fmt::format("{},{}", grid.width, grid.height));

        // The area from the first cell to the last one
        if (scaling.xResolution || scaling.yResolution)
        {
          auto r = grid.area;
          const auto toLonLat = transformation(*target, *spatialReference("EPSG:4326"));
          if (!toLonLat.apply(r.x1, r.y1) || !toLonLat.apply(r.x2, r.y2))
            throw Fmi::Exception(BCP, "The area cannot be expressed in longitude and latitude");
          dlReq.setParameter("bbox", fmt::format("{},{},{},{}", r.x1, r.y1, r.x2, r.y2));
          projectedRectangle = (target->IsGeographic() == 0);
        }
      }
    }

    // Fill ReqParams from the translated request
    ReqParams reqParams;
    const auto &producer = fillReqParams(dlReq, reqParams, *itsConfig, *itsQEngine, itsGridEngine);
    reqParams.outputCornersNeeded = true;
    reqParams.bboxIsProjectedRectangle = projectedRectangle;

    // The fields are optional: all the parameters of the querydata by default
    if (!dlReq.getParameter("param") && reqParams.dataSource == QueryData)
    {
      const auto metadata = querydataMetadata(*itsQEngine, collectionId);

      string names;
      if (metadata)
        for (const auto &p : metadata->parameters)
          names += (names.empty() ? "" : ",") + p.name;

      if (!names.empty())
        dlReq.setParameter("param", names);
    }

    // Grid parameter names include the level and the forecast type, there are no defaults
    if (!dlReq.getParameter("param") && reqParams.dataSource != QueryData)
      throw Fmi::Exception(BCP,
                           "The properties option is required with source=" +
                               Spine::optional_string(theRequest.getParameter("source"), "grid"));

    // Construct Query from the translated request
    auto query = Query(dlReq, itsGridEngine, reqParams.originTime, reqParams.test);
    query.checkTimeZone(itsGeoEngine->getTimeZones());

    // OGC API: an instant without data is not found. /download moves it to the next data time.
    const auto datetime = Spine::optional_string(theRequest.getParameter("datetime"), "");
    if (!datetime.empty() && datetime.find('/') == string::npos &&
        !dlReq.getParameter("origintime"))
    {
      const auto t =
          (boost::iequals(query.timeZone, "utc")
               ? Fmi::TimeParser::parse(datetime)
               : Fmi::TimeParser::parse(
                     datetime, itsGeoEngine->getTimeZones().time_zone_from_string(query.timeZone))
                     .utc_time());
      if (!isDataTime(extent(collectionId)["temporal"], t))
      {
        setProblemResponse(theResponse,
                           Spine::HTTP::Status::not_found,
                           "Not Found",
                           "No data at datetime " + datetime);
        return;
      }
    }

    // Determine start/end times
    Fmi::DateTime startTime;
    Fmi::DateTime endTime;

    if (!reqParams.startTime.empty())
      startTime = query.tOptions.startTime;
    if (!reqParams.endTime.empty())
      endTime = query.tOptions.endTime;

    // Create and initialize the streamer
    string filename;
    const auto streamer = createStreamer(dlReq,
                                         *itsConfig,
                                         *itsQEngine,
                                         itsGridEngine,
                                         itsGeoEngine,
                                         reqParams,
                                         producer,
                                         query,
                                         startTime,
                                         endTime,
                                         filename);

    // The first grid has been loaded, the area and the times of the coverage are known
    setExtentHeaders(theResponse, *streamer);

    theResponse.setContent(streamer);

    theResponse.setStatus(Spine::HTTP::Status::ok);

    // Set appropriate MIME type based on output format
    theResponse.setHeader("Content-Type", getMimeType(reqParams.outputFormat));
    theResponse.setHeader("Content-Disposition", string("attachment; filename=") + filename);
    theResponse.setHeader("Access-Control-Allow-Origin", "*");

    // Cache headers
    const int expires_seconds = 60;
    Fmi::DateTime t_now = Fmi::SecondClock::universal_time();
    Fmi::DateTime t_expires = t_now + Fmi::Seconds(expires_seconds);
    std::shared_ptr<Fmi::TimeFormatter> tformat(Fmi::TimeFormatter::create("http"));

    theResponse.setHeader("Cache-Control",
                          ("public, max-age=" + Fmi::to_string(expires_seconds)));
    theResponse.setHeader("Expires", tformat->format(t_expires));
    theResponse.setHeader("Last-Modified", tformat->format(t_now));
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "handleCoverage failed!");
  }
}

}  // namespace Download
}  // namespace Plugin
}  // namespace SmartMet
