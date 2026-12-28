// ======================================================================
/*!
 * \brief SmartMet download service plugin; netcdf streaming
 */
// ======================================================================

#include "NetCdfStreamer.h"
#include "Datum.h"
#include "ParamConfig.h"
#include "Query.h"
#include "Resources.h"
#include "Tools.h"
#include <boost/algorithm/string.hpp>
#include <boost/format.hpp>
#include <boost/lexical_cast.hpp>
#include <fmt/format.h>
#include <gis/CoordinateMatrix.h>
#include <gis/OGRSpatialReferenceFactory.h>
#include <gis/ProjInfo.h>
#include <gis/SpatialReference.h>
#include <grid-content/queryServer/definition/ParameterValues.h>
#include <grid-content/queryServer/definition/Query.h>
#include <grid-content/queryServer/definition/QueryParameter.h>
#include <grid-files/common/Coordinate.h>
#include <macgyver/Cancellation.h>
#include <macgyver/DateTime.h>
#include <macgyver/Exception.h>
#include <macgyver/LocalDateTime.h>
#include <macgyver/StringConversion.h>
#include <newbase/NFmiArea.h>
#include <newbase/NFmiDataMatrix.h>
#include <newbase/NFmiGlobals.h>
#include <newbase/NFmiGrid.h>
#include <newbase/NFmiLatLonArea.h>
#include <newbase/NFmiParam.h>
#include <newbase/NFmiRotatedLatLonArea.h>
#include <newbase/NFmiSaveBaseFactory.h>
#include <newbase/NFmiString.h>
#include <spine/Convenience.h>
#include <spine/HTTP.h>
#include <spine/Parameter.h>
#include <spine/Thread.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <ncFile.h>
#include <ncFloat.h>
#include <ncInt.h>
#include <ncShort.h>
#include <ncVarAtt.h>
#include <ogr_spatialref.h>
#include <optional>
#include <sstream>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace
{
// The NetCDF library is not thread safe, even separate files share global data structures.
// The mutex must be held during all calls to the library.
SmartMet::Spine::MutexType myFileOpenMutex;
}  // namespace

// Keep the NetCDF error message as the cause
// An expression, so that the calls can end with a semicolon
#define CHECK(x, message)                                                          \
  ([&, checkFunction = static_cast<const char*>(__PRETTY_FUNCTION__)] {            \
    try                                                                            \
    {                                                                              \
      x;                                                                           \
    }                                                                              \
    catch (...)                                                                    \
    {                                                                              \
      throw Fmi::Exception::Trace(__FILE__, __LINE__, checkFunction, message);     \
    }                                                                              \
  }())


using namespace std;
using namespace netCDF;

namespace SmartMet
{
namespace Plugin
{
namespace Download
{
namespace
{
// The file name must be unique also when the same thread creates several streamers,
// since a streamer may still be streaming when the thread handles the next request

std::string temporaryFileName(const std::string &theDirectory)
{
  static std::atomic<unsigned long> counter{0};
  return fmt::format("{}/dls_{}_{}", theDirectory, getpid(), ++counter);
}

// The coordinate reference system of a rotated latlon area in rotated degrees, as for grid
// data. The spatial reference of the area itself has the rotated coordinates in metres.

std::unique_ptr<OGRSpatialReference> rotatedLatLonSRS(const NFmiRotatedLatLonArea& area)
{
  auto srs = std::make_unique<OGRSpatialReference>();
  const auto& southernPole = area.SouthernPole();

  if ((srs->SetGeogCS("FMI_Sphere", "FMI_2007", "FMI_Sphere", kRearth, 0) != OGRERR_NONE) ||
      (srs->SetDerivedGeogCRSWithPoleRotationGRIBConvention(
           "RotatedLatlon", southernPole.Y(), southernPole.X(), 0) != OGRERR_NONE))
    throw Fmi::Exception(BCP, "Failed to create a rotated latlon spatial reference")
        .addParameter("GDAL error", CPLGetLastErrorMsg());

  srs->SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
  return srs;
}
}  // namespace


NetCdfStreamer::NetCdfStreamer(const Spine::HTTP::Request &req,
                               const Config &config,
                               const Query &query,
                               const Producer &producer,
                               const ReqParams &reqParams)
    : DataStreamer(req, config, query, producer, reqParams),
      itsFilename(temporaryFileName(config.getTempDirectory())),
      itsLoadedFlag(false)
{
}

// ----------------------------------------------------------------------
/*!
 * \brief Remove temporary files of server processes which no longer run
 *
 * The files are removed when the streamer is destroyed, but a crash or a
 * kill leaves them behind (BRAINSTORM-2489). Several servers may share the
 * directory, so only files of processes which do not exist are removed.
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::removeStaleTemporaryFiles(const std::string &theDirectory)
{
  try
  {
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(theDirectory, ec))
    {
      const auto name = entry.path().filename().string();
      // Temporary files are named dls_<pid>_...
      if (name.compare(0, 4, "dls_") != 0)
        continue;
      const auto underscore = name.find('_', 4);
      if (underscore == std::string::npos)
        continue;
      const auto parsed = Fmi::stoi_opt(name.substr(4, underscore - 4));
      if (!parsed || *parsed <= 0)
        continue;
      const int pid = *parsed;

      if (pid == getpid() || kill(pid, 0) == 0 || errno != ESRCH)
        continue;

      if (std::filesystem::remove(entry.path(), ec))
        std::cout << Spine::log_time_str() << " Download: removed stale temporary file "
                  << entry.path().string() << std::endl;
    }
  }
  catch (...)
  {
    Fmi::Exception::Trace(BCP, "Failed to remove stale temporary files").printError();
  }
}

NetCdfStreamer::~NetCdfStreamer()
{
  if (itsStream.is_open())
    itsStream.close();

  if (itsFile)
  {
    // Closes the file if it is still open
    Spine::WriteLock lock(myFileOpenMutex);
    itsFile.reset();
  }

  unlink(itsFilename.c_str());
}

void NetCdfStreamer::requireNcFile()
try
{
  // Require a started NetCDF file

  if (itsFile)
    return;

  itsFile.reset(new netCDF::NcFile(
      itsFilename,
      netCDF::NcFile::replace,
      netCDF::NcFile::classic64));
}
catch (...)
{
  throw Fmi::Exception(BCP, "Operation failed!");
}

namespace
{
// Read the next chunk of the file, or an empty string at the end of the file
std::string readFileChunk(std::ifstream &stream, unsigned int chunkLength)
{
  std::string chunk;
  if (!stream.eof())
  {
    std::unique_ptr<char[]> mesg(new char[chunkLength]);

    stream.read(mesg.get(), chunkLength);
    std::streamsize mesg_len = stream.gcount();

    if (mesg_len > 0)
      chunk = std::string(mesg.get(), mesg_len);
  }
  return chunk;
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Load all the data into the output file and open it for streaming
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::loadFile()
{
  string chunk;

  // The data is first loaded into a netcdf file (memory mapped filesystem assumed).
  //
  // Note: the data is loaded from 'itsGridValues'; 'chunk' serves only as 'end of data'
  // indicator.
  //
  for (bool more = true; more; more = !itsLoadedFlag)
  {
    // The temporary file is removed and the NetCDF file closed by the destructor
    Fmi::check_cancelled();

    extractData(chunk);

    if (chunk.empty())
      itsLoadedFlag = true;
    else
      storeParamValues();
  }

  // Then outputting the file/data in chunks
  //
  // Unset NcFile pointer has caused crashes when calling close(); (possible) reason is
  // that when query initialization (hasRequestedData(), checking at least some requested
  // data is available) has succeeded and then 1'st call to extractData has for any reason
  // returned an empty result (denoting end of data), NcFile object has not been created.
  //
  // Possible empty query result for 1'st grid is now checked by query initialization and
  // "no data" exception is thrown if nothing was returned.

  if (!itsFile)
    throw Fmi::Exception(BCP, "Netcdf file object is unset");

  {
    Spine::WriteLock lock(myFileOpenMutex);
    itsFile->close();
  }

  itsStream.open(itsFilename, ifstream::in | ifstream::binary);

  if (!itsStream)
  {
    const auto error = errno;
    throw Fmi::Exception(BCP, "Unable to open file stream")
        .addParameter("File", itsFilename)
        .addParameter("Error", std::strerror(error));
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get next chunk of data. Called from SmartMet server code
 *
 */
// ----------------------------------------------------------------------

std::string NetCdfStreamer::getChunk()
{
  try
  {
    try
    {
      string chunk;

      if (!itsDoneFlag)
      {
        if (!itsLoadedFlag)
          loadFile();

        chunk = readFileChunk(itsStream, itsChunkLength);

        if (chunk.empty())
          itsDoneFlag = true;
      }

      if (itsDoneFlag)
        setStatus(ContentStreamer::StreamerStatus::EXIT_OK);

      return chunk;
    }
    catch (...)
    {
      setStatus(ContentStreamer::StreamerStatus::EXIT_ERROR);
      itsDoneFlag = true;

      // The server ends a cancelled response
      Fmi::rethrow_if_cancelled();

      Fmi::Exception exception(BCP, "Request processing exception!", nullptr);
      exception.addParameter("URI", itsURI);

      std::cerr << exception.getStackTrace();
    }

    return "";
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// void dimDeleter(const netCDF::NcDim& /* dim */) {}

// ----------------------------------------------------------------------
/*!
 * \brief Add dimension.
 *
 *    Note: Dimensions are owned by the netcdf file object
 */
// ----------------------------------------------------------------------

netCDF::NcDim NetCdfStreamer::addDimension(const string &dimName, long dimSize)
{
  try
  {
    return itsFile->addDim(dimName, dimSize);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// void varDeleter(NcVar * /* var */) {}

// ----------------------------------------------------------------------
/*!
 * \brief Add variable
 *
 *    Note: Variables are owned by the netcdf file object
 */
// ----------------------------------------------------------------------

netCDF::NcVar NetCdfStreamer::addVariable(const string &varName,
                                          const netCDF::NcType& dataType,
                                          const netCDF::NcDim& dim1,
                                          const netCDF::NcDim& dim2,
                                          const netCDF::NcDim& dim3,
                                          const netCDF::NcDim& dim4,
                                          const netCDF::NcDim& dim5)
{
  try
  {
    std::vector<netCDF::NcDim> dims;
    if (not dim1.isNull()) dims.push_back(dim1);
    if (not dim2.isNull()) dims.push_back(dim2);
    if (not dim3.isNull()) dims.push_back(dim3);
    if (not dim4.isNull()) dims.push_back(dim4);
    if (not dim5.isNull()) dims.push_back(dim5);

    auto var = itsFile->addVar(varName, dataType, dims);
    return var;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Add coordinate variable
 *
 */
// ----------------------------------------------------------------------

netCDF::NcVar NetCdfStreamer::addCoordVariable(const string &dimName,
                                               long dimSize,
                                               const netCDF::NcType& dataType,
                                               const string& stdName,
                                               const string& unit,
                                               const string& axisType,
                                               netCDF::NcDim &dim)
{
  try
  {
    dim = addDimension(dimName, dimSize);

    auto var = addVariable(dimName, dataType, dim);
    var.putAtt("standard_name", stdName);
    var.putAtt("units", unit);

    if (!axisType.empty())
      var.putAtt("axis", axisType);

    return var;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

#if 0
// ----------------------------------------------------------------------
/*!
 * \brief Add attribute
 *
 */
// ----------------------------------------------------------------------
template <typename T1, typename T2>
void NetCdfStreamer::addAttribute(T1 resource, const std::string& attrName,const T2& attrValue)
{
  try
  {
    if constexpr (std::is_same<T2, char *>::value)
    {
      resource.putAtt(attrName, std::string(attrValue));
    }
    else if constexpr (std::is_same<T2, std::string>::value)
    {
      resource.putAtt(attrName, attrValue);
    }
    else
    {
      resource.putAtt(attrName, getNcType<T2>(), attrValue);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

template <typename T1, typename T2>
void NetCdfStreamer::addAttribute(T1 resource, const std::string& attrName, int nValues, const T2 *attrValues)
{
  try
  {
    if constexpr (std::is_same<T2, char *>::value)
    {
      std::vector<std::string> strValues;
      strValues.reserve(nValues);
      for (int i = 0; i < nValues; i++)
      {
        strValues.push_back(attrValues[i]);
      }
      resource.putAtt(attrName.c_str(), nValues, strValues.data());
    }
    else if constexpr (std::is_same<T2, std::string>::value)
    {
      resource.putAtt(attrName.c_str(), nValues, attrValues);
    }
    else
    {
      resource.putAtt(attrName.c_str(), getNcType<T2>(), nValues, attrValues);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}
#endif

// ----------------------------------------------------------------------
/*!
 * \brief Get time offset as number of timesteps of given length
 *
 */
// ----------------------------------------------------------------------

namespace
{
int getTimeOffset(const Fmi::DateTime &t1, const Fmi::DateTime& t2, long timeStep)
{
  try
  {
    if (timeStep < DataStreamer::minutesInDay)
    {
      auto td = t1 - t2;

      if ((timeStep < 60) || (timeStep % 60))
        return (td.hours() * 60) + td.minutes();

      return ((td.hours() * 60) + td.minutes()) / 60;
    }
    if (timeStep == DataStreamer::minutesInDay)
    {
      auto dd = t1.date() - t2.date();
      return dd;
    }
    if (timeStep == DataStreamer::minutesInMonth)
    {
      Fmi::Date d1(t1.date());
      Fmi::Date d2(t2.date());
      return (12 * (d1.year() - d2.year())) + (d1.month() - d2.month());
    }
    if (timeStep == DataStreamer::minutesInYear)
    {
      return t1.date().year() - t2.date().year();
    }

    throw Fmi::Exception(BCP, "Invalid time step length " + boost::lexical_cast<string>(timeStep));
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Add time dimension
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::addTimeDimension()
{
  try
  {
    // Determine time unit.
    //
    // Supported units are minutes, hours, days, months and years ('common_years').
    //
    // Note: NetCDF Climate and Forecast (CF) Metadata Conventions (Version 1.6, 5 December, 2011):
    //
    // 		 "We recommend that the unit year be used with caution. The Udunits package defines
    // a
    // year to be exactly
    //		  365.242198781 days (the interval between 2 successive passages of the sun through
    // vernal equinox).
    //		  It is not a calendar year. Udunits includes the following definitions for years: a
    // common_year is 365 days,
    // 		  a leap_year is 366 days, a Julian_year is 365.25 days, and a Gregorian_year is
    // 365.2425
    // days.
    //		  For similar reasons the unit month, which is defined in udunits.dat to be exactly
    // year/12, should also be used with caution."

    string timeUnit;
    long timeStep = ((itsReqParams.timeStep > 0) ? itsReqParams.timeStep : itsDataTimeStep);

    if ((timeStep == 60) || ((timeStep > 0) && (timeStep < minutesInDay) && ((timeStep % 60) == 0)))
      timeUnit = "hours";
    else if (timeStep == minutesInDay)
      timeUnit = "days";
    else if (timeStep == minutesInMonth)
      timeUnit = "months";
    else if (timeStep == minutesInYear)
      timeUnit = "common_years";
    else if ((timeStep > 0) && (timeStep < minutesInDay))
    {
      timeUnit = "minutes";
      timeStep = 1;
    }
    else
      throw Fmi::Exception(BCP,
                           "Invalid data timestep " + boost::lexical_cast<string>(timeStep) +
                               " for producer '" + itsReqParams.producer + "'");

    itsTimeAxisStep = timeStep;

    auto timeIter = itsDataTimes.begin();
    Fmi::DateTime startTime = itsDataTimes.front().utc_time();
    size_t timeSize = 0;
    itsTimeValues.resize(itsDataTimes.size());
    int *times = itsTimeValues.data();

    for (; (timeIter != itsDataTimes.end()); timeIter++, timeSize++)
    {
      long period = getTimeOffset(timeIter->utc_time(), startTime, timeStep);

      if ((timeSize > 0) && (times[timeSize - 1] >= period))
        throw Fmi::Exception(BCP,
                             "Invalid time offset " + boost::lexical_cast<string>(period) + "/" +
                                 boost::lexical_cast<string>(times[timeSize - 1]) + " (validtime " +
                                 Fmi::to_iso_string(timeIter->utc_time()) + " timestep " +
                                 boost::lexical_cast<string>(timeStep) + ") for producer '" +
                                 itsReqParams.producer + "'");

      times[timeSize] = period;
    }

    const Fmi::Date d = startTime.date();
    auto gm = d.month();
    Fmi::TimeDuration td(startTime.time_of_day());

    ostringstream os;

    os << d.year() << "-" << boost::format("%02d-%02d") % gm % d.day()
       << boost::format(" %02d:%02d:%02d") % td.hours() % td.minutes() % td.seconds();

    string timeUnitDef = timeUnit + " since " + os.str();

    itsTimeDim = addDimension("time", timeSize);

    itsTimeVar = addVariable("time", ncInt, itsTimeDim);
    itsTimeVar.putAtt("long_name", "time");
    itsTimeVar.putAtt("calendar", "gregorian");
    itsTimeVar.putAtt("units", timeUnitDef);

    try
    {
      itsTimeVar.putVar(times);
    }
    catch (...)
    {
      throw Fmi::Exception::Trace(BCP, "Failed to store validtimes");
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get time period name
 *
 */
// ----------------------------------------------------------------------

namespace
{
string getPeriodName(long periodLengthInMinutes)
{
  try
  {
    if (periodLengthInMinutes < 60)
      return boost::lexical_cast<string>(periodLengthInMinutes) + "min";
    if (periodLengthInMinutes == 60)
      return "h";
    if ((periodLengthInMinutes < DataStreamer::minutesInDay) &&
             ((DataStreamer::minutesInDay % periodLengthInMinutes) == 0))
      return boost::lexical_cast<string>(periodLengthInMinutes / 60) + "h";
    if (periodLengthInMinutes == DataStreamer::minutesInDay)
      return "d";
    if (periodLengthInMinutes == DataStreamer::minutesInMonth)
      return "mon";
    if (periodLengthInMinutes == DataStreamer::minutesInYear)
      return "y";

    return boost::lexical_cast<string>(periodLengthInMinutes);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Get ensemble dimension name
 *
 */
// ----------------------------------------------------------------------

string NetCdfStreamer::getEnsembleDimensionName(
    T::ForecastType forecastType, T::ForecastNumber forecastNumber) const
{
  try
  {
    if (!isEnsembleForecast(forecastType))
      return "";

    return "ensemble_" + Fmi::to_string(forecastType) + "_" + Fmi::to_string(forecastNumber);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get ensemble dimension by ensemble type and number
 *
 */
// ----------------------------------------------------------------------

NcDim NetCdfStreamer::getEnsembleDimension(
    T::ForecastType forecastType, T::ForecastNumber forecastNumber,
    string &ensembleDimensionName) const
{
  try
  {
    ensembleDimensionName = getEnsembleDimensionName(forecastType, forecastNumber);
    if (ensembleDimensionName.empty())
      return {};

    return itsFile->getDim(ensembleDimensionName);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

NcDim NetCdfStreamer::getEnsembleDimension(
    T::ForecastType forecastType, T::ForecastNumber forecastNumber) const
{
  try
  {
    string ensembleDimensionName;
    return getEnsembleDimension(forecastType, forecastNumber, ensembleDimensionName);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Add ensemble dimensions
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::addEnsembleDimensions()
{
  try
  {
    vector<string> paramParts;
    string ensembleDimName;

    for (auto it = itsDataParams.begin(); (it != itsDataParams.end()); it++)
    {
      // Create ensemble dimension when applicable
      //
      // Take forecast type/number from radon parameter names, e.g. T-K:MEPS:1093:2:92500:3:3

      itsQuery.parseRadonParameterName(it->name(), paramParts);
      auto forecastType = getForecastType(it->name(), paramParts);
      auto forecastNumber = getForecastNumber(it->name(), paramParts);

      // Ensemble dimension might already be created or is not created at all for given parameter

      if (
          getEnsembleDimension(forecastType, forecastNumber, ensembleDimName).isNull() ||
          ensembleDimName.empty()
         )
        continue;

      auto ensembleVar =
          addCoordVariable(ensembleDimName, 1, ncShort, "ensemble", "", "Ensemble", itsEnsembleDim);
//        addCoordVariable(ensembleDimName, 1, ncShort, "realization", "", "E", itsEnsembleDim);

      ensembleVar.putAtt("long_name", "Ensemble member");

      short forecastNumberDimValue = forecastNumber;
      ensembleVar.putVar(&forecastNumberDimValue);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Add ensemble dimension
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::addEnsembleDimension()
{
  try
  {
    if (itsReqParams.dataSource == GridContent)
    {
      addEnsembleDimensions();
      return;
    }

    // Create dimension if ensemble is applicable

    if (itsGridMetaData.forecastType < 0)
      return;

    auto ensembleVar =
        addCoordVariable("ensemble", 1, ncShort, "ensemble", "", "Ensemble", itsEnsembleDim);
//      addCoordVariable("ensemble", 1, ncShort, "realization", "", "E", itsEnsembleDim);

    ensembleVar.putAtt("long_name", "Ensemble member");

    short forecastNumberDimValue = itsGridMetaData.forecastNumber;
    ensembleVar.putVar(&forecastNumberDimValue);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Add time period length specific time dimension
 *		by copying the 'time' dimension
 */
// ----------------------------------------------------------------------

NcDim NetCdfStreamer::addTimeDimension(long periodLengthInMinutes,
                                       NcVar &tVar)
{
  try
  {
    string name("time_" + getPeriodName(periodLengthInMinutes));

    auto tDim = addDimension(name, itsTimeDim.getSize());
    tVar = addVariable(name, ncInt, tDim);

    CHECK(tVar.putVar(itsTimeValues.data()), "Storing time values failed");

    tVar.putAtt("long_name", "time");
    tVar.putAtt("calendar", "gregorian");

    NcVarAtt uAtt = itsTimeVar.getAtt("units");
    const std::size_t uAttSize = uAtt.getAttLength();
    std::vector<char> uAttBuf(uAttSize);
    uAtt.getValues(uAttBuf.data());

    string unit(uAttBuf.data(), uAttBuf.size());
    tVar.putAtt("units", unit);

    return tDim;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get level type name, direction of positive values and unit
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::getLevelTypeAttributes(FmiLevelType levelType,
                                            string &name,
                                            string &positive,
                                            string &unit) const
{
  try
  {
    bool gridContent = (itsReqParams.dataSource == GridContent);

    unit.clear();

    if (isPressureLevel(levelType, gridContent))
    {
      name = "pressure";
      positive = "down";
      unit = "hPa";
    }
    else if (isHybridLevel(levelType, gridContent))
    {
      name = "hybrid";
      positive = "up";
    }
    else if (isHeightLevel(levelType, 0, gridContent))
    {
      name = "height";
      positive = "up";
      unit = "m";
    }
    else if (isDepthLevel(levelType, 0, gridContent))
    {
      name = "depth";
      unit = "m";

      if ((! gridContent) && (levelType != itsNativeLevelType))
        // kFmiHeight with negative levels
        //
        positive = "up";
      else
        positive = (itsPositiveLevels ? "down" : "up");
    }
    else
      throw Fmi::Exception(
          BCP, "Unrecognized level type " + boost::lexical_cast<string>(levelType));
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get level dimension by radon parameter name
 *
 */
// ----------------------------------------------------------------------

namespace
{
string paramNameWithoutLevel(const vector<string> &paramParts)
{
  try
  {
    return paramParts[0] + ":" + paramParts[1] + ":" + paramParts[2] + ":" +
           paramParts[3] + ":" + paramParts[5] + ":" + paramParts[6];
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}
string paramNameWithoutLevel(const Query &query, const string &paramName)
{
  try
  {
    vector<string> paramParts;
    query.parseRadonParameterName(paramName, paramParts);

    return paramNameWithoutLevel(paramParts);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}
}

NcDim NetCdfStreamer::getLevelDimension(
    const string &paramName, string &levelDimName) const
{
  try
  {
    vector<string> paramParts;
    itsQuery.parseRadonParameterName(paramName, paramParts);

    levelDimName.clear();

    auto levelDim = itsLevelDimensions.find(paramNameWithoutLevel(itsQuery, paramName));

    if (levelDim == itsLevelDimensions.end())
      return {};

    levelDimName = levelDim->second;

    return itsFile->getDim(levelDimName);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get level dimension and index by radon parameter name and level value
 *
 */
// ----------------------------------------------------------------------

NcDim NetCdfStreamer::getLevelDimAndIndex(
    const string &paramName, int paramLevel, int &levelIndex) const
{
  try
  {
    string levelDimName;

    levelIndex = -1;

    auto levelDim = getLevelDimension(paramName, levelDimName);

    if (levelDim.isNull())
      return levelDim;

    auto it = itsDimensionLevels.find(levelDimName);

    if (it == itsDimensionLevels.end())
      throw Fmi::Exception::Trace(BCP, "Internal error: level dimension not found");

    auto itl = it->second.cbegin();

    for (; (itl != it->second.cend()); itl++)
    {
      levelIndex++;

      if (*itl == paramLevel)
        break;
    }

    if (itl == it->second.cend())
      throw Fmi::Exception::Trace(BCP, "Internal error: level not found");

    return levelDim;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

namespace
{
// Use the same level dimension for the remaining parameters which have the same levels, and
// clear their levels so that no new dimension is created for them
template <typename ParamLevels, typename LevelDimensions>
void shareLevelDimension(ParamLevels &paramLevels,
                         typename ParamLevels::iterator itp,
                         const std::string &varName,
                         LevelDimensions &levelDimensions)
{
  for (auto itp2 = next(itp); (itp2 != paramLevels.end()); itp2++)
  {
    if (itp2->second == itp->second)
    {
      levelDimensions.insert(make_pair(itp2->first, varName));
      itp2->second.clear();
    }
  }
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Add level dimensions
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::addLevelDimensions()
{
  try
  {
    // Add level dimension for each unique leveltype/levels combination. Level dimension is not used
    // for ground and entire atmosphere data.
    //
    // Take level types/numbers from radon parameter names, e.g. T-K:MEPS:1093:2:92500:4:0
    //
    // First collect all parameters and levels using leveltype as the top level map key, storing
    // it's parameters and their levels into a map

    using ParamLevels = map<string, set<int>>;
    using DirectionAndUnit = pair<string, string>;
    using DimensionAttributes = map<string, DirectionAndUnit>;
    using LevelTypeLevels = map<FmiLevelType, ParamLevels>;
    LevelTypeLevels levelTypeLevels;
    DimensionAttributes dimensionAttributes;
    vector<string> paramParts;

    for (auto it = itsDataParams.begin(); (it != itsDataParams.end()); it++)
    {
      itsQuery.parseRadonParameterName(it->name(), paramParts);
      auto levelType = (FmiLevelType)getParamLevelId(it->name(), paramParts);

      if (!(
            isPressureLevel(levelType, true) || isHybridLevel(levelType, true) ||
            isHeightLevel(levelType, 0, true) || isDepthLevel(levelType, 0, true)
         ))
        continue;

      auto itlt = levelTypeLevels.find(levelType);
      if (itlt == levelTypeLevels.end())
        itlt = levelTypeLevels.insert(make_pair(levelType, ParamLevels())).first;

      string paramName = paramNameWithoutLevel(paramParts);

      auto itp = itlt->second.find(paramName);
      if (itp == itlt->second.end())
        itp = itlt->second.insert(make_pair(paramName, set<int>())).first;

      itp->second.insert(getParamLevel(it->name(), paramParts));
    }

    // Clear duplicate level sets to use the same dimension variable for the parameters

    string levelTypeName;
    string levelDirectionPositive;
    string varName;
    string unit;
    size_t nDims = 0;

    for (auto itlt = levelTypeLevels.begin(); (itlt != levelTypeLevels.end()); itlt++)
    {
      getLevelTypeAttributes(itlt->first, levelTypeName, levelDirectionPositive, unit);

      for (auto itp = itlt->second.begin(); (itp != itlt->second.end()); itp++)
      {
        if (itp->second.empty())
          continue;

        varName = levelTypeName + "_" + Fmi::to_string(++nDims);

        itsDimensionLevels.insert(make_pair(varName, itp->second));
        dimensionAttributes.insert(make_pair(varName, make_pair(levelDirectionPositive, unit)));
        itsLevelDimensions.insert(make_pair(itp->first, varName));

        shareLevelDimension(itlt->second, itp, varName, itsLevelDimensions);
      }
    }

    // Add dimensions. Grid pressure levels are Pa, output level is hPa

    for (auto itd = itsDimensionLevels.begin(); (itd != itsDimensionLevels.end()); itd++)
    {
      auto itda = dimensionAttributes.find(itd->first);

      auto levelVar = addCoordVariable(
          itd->first, itd->second.size(), ncFloat, "level", itda->second.second, "Z", itsLevelDim);

      levelVar.putAtt("long_name", itd->first + " levels");
      levelVar.putAtt("positive", itda->second.first);

      float levels[itd->second.size()];
      size_t nLevels = 0;
      bool hPa = (itda->second.second == "hPa");

      for (auto level : itd->second)
        levels[nLevels++] = (hPa ? (level / 100) : level);

      levelVar.putVar(levels);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Add level dimension
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::addLevelDimension()
{
  try
  {
    if (itsReqParams.dataSource == GridContent)
    {
      addLevelDimensions();
      return;
    }

    if (isSurfaceLevel(itsLevelType))
      return;

    string name;
    string positive;
    string unit;
    getLevelTypeAttributes(itsLevelType, name, positive, unit);

    auto levelVar =
        addCoordVariable(name, itsDataLevels.size(), ncFloat, "level", unit, "Z", itsLevelDim);

    levelVar.putAtt("long_name", (levelVar.getName()) + " level");
    levelVar.putAtt("positive", positive);

    float levels[itsDataLevels.size()];
    int i = 0;

    // The levels must be in the order the data is stored in, which is the order of the
    // source data: for example pressure levels are usually in descending order

    for (auto level = itsSortedDataLevels.begin(); (level != itsSortedDataLevels.end());
         level++, i++)
    {
      levels[i] = (float)*level;
    }

    levelVar.putVar(levels);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set spheroid and wkt attributes
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setSpheroidAndWKT(const NcVar &crsVar,
                                       OGRSpatialReference *geometrySRS,
                                       const string &areaWKT)
{
  try
  {
    string srsWKT = (geometrySRS ? getWKT(geometrySRS) : "");
    string ellipsoid;
    const string &WKT = (geometrySRS ? srsWKT : areaWKT);
    double radiusOrSemiMajor = NAN;
    double invFlattening = NAN;

    extractSpheroidFromGeom(geometrySRS, areaWKT, ellipsoid, radiusOrSemiMajor, invFlattening);

    if (invFlattening > 0)
    {
      crsVar.putAtt("semi_major", NcType::nc_DOUBLE, radiusOrSemiMajor);
      crsVar.putAtt("inverse_flattening", NcType::nc_DOUBLE, invFlattening);
    }
    else
      crsVar.putAtt("earth_radius", NcType::nc_DOUBLE, radiusOrSemiMajor);

    crsVar.putAtt("crs_wkt", WKT);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set latlon projection metadata
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setLatLonGeometry(const NcVar &crsVar)
{
  try
  {
    crsVar.putAtt("grid_mapping_name", "latitude_longitude");
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set rotated latlon projection metadata
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setRotatedLatlonGeometry(const NcVar& crsVar, const NFmiPoint& southernPole)
{
  try
  {
    // Note: grid north pole longitude (0 +) 180 works for longitude 0 at least

    crsVar.putAtt("grid_mapping_name", "rotated_latitude_longitude");
    crsVar.putAtt("grid_north_pole_latitude", NcType::nc_DOUBLE, 0 - southernPole.Y());
    crsVar.putAtt("grid_north_pole_longitude", NcType::nc_DOUBLE, southernPole.X() + 180);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set stereographic projection metadata
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setStereographicGeometry(const NcVar &crsVar,
                                              const NFmiArea *area)
{
  try
  {
    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();
    double lon_0 = NAN;
    double lat_0 = NAN;
    double lat_ts = NAN;
    double k_0 = 1;
    double x_0 = 0;
    double y_0 = 0;

    if ((!geometrySRS) && (!area))
      throw Fmi::Exception(BCP, "Internal error, either SRS or NFmiArea is required");

    if (!geometrySRS)
    {
      auto projInfo = area->SpatialReference().projInfo();

      auto opt_lon_0 = projInfo.getDouble("lon_0");
      auto opt_lat_0 = projInfo.getDouble("lat_0");
      auto opt_lat_ts = projInfo.getDouble("lat_ts");
      auto opt_k_0 = projInfo.getDouble("k_0");
      auto opt_k = projInfo.getDouble("k");
      auto opt_x_0 = projInfo.getDouble("x_0");
      auto opt_y_0 = projInfo.getDouble("y_0");
      lon_0 = (opt_lon_0 ? *opt_lon_0 : 0);
      lat_0 = (opt_lat_0 ? *opt_lat_0 : 90);
      lat_ts = (opt_lat_ts ? *opt_lat_ts : 90);
      k_0 = (opt_k_0 ? *opt_k_0 : (opt_k ? *opt_k : 1));
      x_0 = (opt_x_0 ? *opt_x_0 : 0);
      y_0 = (opt_y_0 ? *opt_y_0 : 0);
    }
    else
    {
      lon_0 = getProjParam(*geometrySRS, SRS_PP_CENTRAL_MERIDIAN);
      lat_ts = getProjParam(*geometrySRS, SRS_PP_LATITUDE_OF_ORIGIN);
      lat_0 = (lat_ts > 0) ? 90 : -90;
    }

    if ((lat_0 == 90) || (lat_0 == -90))
    {
      crsVar.putAtt("grid_mapping_name", "polar_stereographic");
      crsVar.putAtt("straight_vertical_longitude_from_pole", NcType::nc_DOUBLE, lon_0);
      crsVar.putAtt("latitude_of_projection_origin", NcType::nc_DOUBLE, lat_0);
      crsVar.putAtt("standard_parallel", NcType::nc_DOUBLE, lat_ts);
    }
    else
    {
      // CF polar_stereographic needs the origin at a pole. The scale of an oblique projection
      // is set at its origin: PROJ does not use lat_ts for oblique stereographic projections

      crsVar.putAtt("grid_mapping_name", "stereographic");
      crsVar.putAtt("longitude_of_projection_origin", NcType::nc_DOUBLE, lon_0);
      crsVar.putAtt("latitude_of_projection_origin", NcType::nc_DOUBLE, lat_0);
      crsVar.putAtt("scale_factor_at_projection_origin", NcType::nc_DOUBLE, k_0);
      crsVar.putAtt("false_easting", NcType::nc_DOUBLE, x_0);
      crsVar.putAtt("false_northing", NcType::nc_DOUBLE, y_0);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set mercator projection metadata
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setMercatorGeometry(const NcVar &crsVar)
{
  try
  {
    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();

    if (!geometrySRS)
      throw Fmi::Exception(BCP, "SRS is not set");

    double lon_0 = getProjParam(*geometrySRS, SRS_PP_CENTRAL_MERIDIAN);

    crsVar.putAtt("grid_mapping_name", "mercator");
    crsVar.putAtt("longitude_of_projection_origin", NcType::nc_DOUBLE, lon_0);

    if (geometrySRS->FindProjParm(SRS_PP_STANDARD_PARALLEL_1) >= 0)
    {
      double lat_ts = getProjParam(*geometrySRS, SRS_PP_STANDARD_PARALLEL_1);
      crsVar.putAtt("standard_parallel", NcType::nc_DOUBLE, lat_ts);
    }
    else
    {
      double scale_factor = getProjParam(*geometrySRS, SRS_PP_SCALE_FACTOR);
      crsVar.putAtt("scale_factor_at_projection_origin", NcType::nc_DOUBLE, scale_factor);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set transverse mercator projection metadata (e.g. EPSG:3067 / TM35FIN)
 *
 *        Parameters are read from the geometry srs, unlike setYKJGeometry()
 *        which hardcodes the YKJ (EPSG:2393) parameters.
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setTransverseMercatorGeometry(const NcVar &crsVar)
{
  try
  {
    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();

    if (!geometrySRS)
      throw Fmi::Exception(BCP, "SRS is not set");

    double lon_0 = getProjParam(*geometrySRS, SRS_PP_CENTRAL_MERIDIAN);
    double lat_0 = getProjParam(*geometrySRS, SRS_PP_LATITUDE_OF_ORIGIN);
    double k_0 = getProjParam(*geometrySRS, SRS_PP_SCALE_FACTOR, true, 1.0);
    double false_easting = getProjParam(*geometrySRS, SRS_PP_FALSE_EASTING, true, 0.0);
    double false_northing = getProjParam(*geometrySRS, SRS_PP_FALSE_NORTHING, true, 0.0);

    crsVar.putAtt("grid_mapping_name", "transverse_mercator");
    crsVar.putAtt("longitude_of_central_meridian", NcType::nc_DOUBLE, lon_0);
    crsVar.putAtt("latitude_of_projection_origin", NcType::nc_DOUBLE, lat_0);
    crsVar.putAtt("scale_factor_at_central_meridian", NcType::nc_DOUBLE, k_0);
    crsVar.putAtt("false_easting", NcType::nc_DOUBLE, false_easting);
    crsVar.putAtt("false_northing", NcType::nc_DOUBLE, false_northing);

    setSpheroidAndWKT(crsVar, geometrySRS);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set YKJ (transverse mercator) projection metadata
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setYKJGeometry(const NcVar &crsVar)
{
  try
  {
    const double lon_0 = 27;               // SRS_PP_CENTRAL_MERIDIAN
    const double lat_0 = 0;                // SRS_PP_LATITUDE_OF_ORIGIN
    const double false_easting = 3500000;  // SRS_PP_FALSE_EASTING

    crsVar.putAtt("grid_mapping_name", "transverse_mercator");
    crsVar.putAtt("longitude_of_central_meridian", NcType::nc_DOUBLE, lon_0);
    crsVar.putAtt("latitude_of_projection_origin", NcType::nc_DOUBLE, lat_0);
    crsVar.putAtt("false_easting", NcType::nc_DOUBLE, false_easting);

    setSpheroidAndWKT(crsVar, Fmi::SpatialReference(2393).get());
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set lcc projection metadata
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setLambertConformalGeometry(const NcVar &crsVar,
                                                 const NFmiArea *area)
{
  try
  {
    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();
    OGRSpatialReference areaSRS;

    if ((!geometrySRS) && (!area))
      throw Fmi::Exception(BCP, "Internal error, either SRS or NFmiArea is required");

    if (!geometrySRS)
    {
      // Copy from the cached factory instead of re-parsing the WKT (proj.db lookup).
      areaSRS = *Fmi::OGRSpatialReferenceFactory::Create(area->WKT());
      geometrySRS = &areaSRS;
    }

    const auto* projection = geometrySRS->GetAttrValue("PROJECTION");
    if (!projection)
      throw Fmi::Exception(BCP, "Geometry PROJECTION not set");

    double lon_0 = getProjParam(*geometrySRS, SRS_PP_CENTRAL_MERIDIAN);
    double lat_0 = getProjParam(*geometrySRS, SRS_PP_LATITUDE_OF_ORIGIN);
    double latin1 = getProjParam(*geometrySRS, SRS_PP_STANDARD_PARALLEL_1);

    crsVar.putAtt("grid_mapping_name", "lambert_conformal_conic");
    crsVar.putAtt("longitude_of_central_meridian", NcType::nc_DOUBLE, lon_0);
    crsVar.putAtt("latitude_of_projection_origin", NcType::nc_DOUBLE, lat_0);

    if (EQUAL(projection, SRS_PT_LAMBERT_CONFORMAL_CONIC_2SP))
    {
      // http://cfconventions.org/Data/cf-conventions/cf-conventions-1.8/cf-conventions.html
      // #table-grid-mapping-attributes
      //
      // .. with the additional convention that the standard parallel nearest the pole
      // (N or S) is provided first

      double latin2 = getProjParam(*geometrySRS, SRS_PP_STANDARD_PARALLEL_2);
      double sp1 = latin1;
      double sp2 = latin2;

      if (((latin1 >= 0) && (latin2 >= 0) && (latin1 < latin2)) ||
          ((latin1 <= 0) && (latin2 <= 0) && (latin1 > latin2)))
      {
        sp1 = latin2;
        sp2 = latin1;
      }

      double sp[] = {sp1, sp2};

      crsVar.putAtt("standard_parallel", NcType::nc_DOUBLE, 2, sp);
    }
    else
      crsVar.putAtt("standard_parallel", NcType::nc_DOUBLE, latin1);

    crsVar.putAtt("grid_mapping_name", "lambert_conformal_conic");
    crsVar.putAtt("longitude_of_central_meridian", NcType::nc_DOUBLE, lon_0);
    crsVar.putAtt("latitude_of_projection_origin", NcType::nc_DOUBLE, lat_0);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set the projection metadata of a PROJ based area
 *
 * GDAL knows the CF-1 grid mappings of the projections, for example the
 * lambert_azimuthal_equal_area of EPSG:3035. The WKT is stored as well
 * (CF-1.7 crs_wkt) so that readers get the exact definition.
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setGdalGeometry(const NcVar &crsVar, const NFmiArea *area)
{
  try
  {
    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();
    OGRSpatialReference areaSRS;

    if ((!geometrySRS) && (!area))
      throw Fmi::Exception(BCP, "Internal error, either SRS or NFmiArea is required");

    if (!geometrySRS)
    {
      areaSRS = *Fmi::OGRSpatialReferenceFactory::Create(area->WKT());
      geometrySRS = &areaSRS;
    }

    char *mappingName = nullptr;
    char **keyValues = nullptr;
    char *units = nullptr;
    if (geometrySRS->exportToCF1(&mappingName, &keyValues, &units, nullptr) != OGRERR_NONE ||
        mappingName == nullptr)
    {
      CPLFree(mappingName);
      CSLDestroy(keyValues);
      CPLFree(units);
      throw Fmi::Exception(BCP, "Unsupported projection in input data");
    }

    crsVar.putAtt("grid_mapping_name", mappingName);

    // Values are numbers or comma separated lists of numbers
    for (char **kv = keyValues; kv != nullptr && *kv != nullptr; ++kv)
    {
      char *key = nullptr;
      const char *value = CPLParseNameValue(*kv, &key);
      if (key == nullptr || value == nullptr)
      {
        CPLFree(key);
        continue;
      }
      std::vector<double> numbers;
      bool numeric = true;
      std::vector<std::string> items;
      const std::string valuestr(value);
      boost::algorithm::split(items, valuestr, boost::is_any_of(","));
      for (const auto &item : items)
      {
        char *end = nullptr;
        numbers.push_back(std::strtod(item.c_str(), &end));
        if (end == item.c_str() || *end != '\0')
          numeric = false;
      }
      if (numeric && !numbers.empty())
        crsVar.putAtt(key, NcType::nc_DOUBLE, numbers.size(), numbers.data());
      else
        crsVar.putAtt(key, value);
      CPLFree(key);
    }
    CPLFree(mappingName);
    CSLDestroy(keyValues);
    CPLFree(units);

    char *wkt = nullptr;
    if (geometrySRS->exportToWkt(&wkt) == OGRERR_NONE && wkt != nullptr)
      crsVar.putAtt("crs_wkt", wkt);
    CPLFree(wkt);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Store projected y and x coordinate variables
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::storeProjectedAxes(const NFmiPoint& p0,
                                        const NFmiPoint& pN,
                                        const GridRange& range)
{
  const size_t x0 = range.x0;
  const size_t y0 = range.y0;
  const size_t xN = range.xN;
  const size_t yN = range.yN;
  const size_t xStep = range.xStep;
  const size_t yStep = range.yStep;

  auto yVar =
      addCoordVariable("y", itsNY, ncFloat, "projection_y_coordinate", "m", "Y", itsYDim);
  auto xVar =
      addCoordVariable("x", itsNX, ncFloat, "projection_x_coordinate", "m", "X", itsXDim);

  double worldY[itsNY];
  double worldX[itsNX];
  double wY = p0.Y();
  double wX = p0.X();
  double stepY = yStep * ((itsNY > 1) ? ((pN.Y() - p0.Y()) / (yN - y0 - 1)) : 0.0);
  double stepX = xStep * ((itsNX > 1) ? ((pN.X() - p0.X()) / (xN - x0 - 1)) : 0.0);

  for (size_t y = 0; (y < itsNY); wY += stepY, y++)
    worldY[y] = wY;
  for (size_t x = 0; (x < itsNX); wX += stepX, x++)
    worldX[x] = wX;

  CHECK(yVar.putVar(worldY), "Failed to store y -coordinates");
  CHECK(xVar.putVar(worldX), "Failed to store x -coordinates");
}

// ----------------------------------------------------------------------
/*!
 * \brief Store y, x and 2d (y,x) lat/lon coordinates of projected querydata
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::storeProjectedCoordinates(const NFmiGrid* grid,
                                               const GridRange& range,
                                               NcVar& latVar,
                                               NcVar& lonVar)
{
  const size_t x0 = range.x0;
  const size_t y0 = range.y0;
  const size_t xN = range.xN;
  const size_t yN = range.yN;
  const size_t xStep = range.xStep;
  const size_t yStep = range.yStep;
  size_t x = 0;
  size_t y = 0;
  size_t n = 0;
  std::unique_ptr<double[]> latPtr(new double[itsNY * itsNX]);
  std::unique_ptr<double[]> lonPtr(new double[itsNY * itsNX]);
  double* lat = latPtr.get();
  double* lon = lonPtr.get();

  // Store y, x and 2d (y,x) lat/lon coordinates.
  //
  // Note: NetCDF Climate and Forecast (CF) Metadata Conventions (Version 1.6, 5 December,
  // 2011):
  //
  // "T(k,j,i) is associated with the coordinate values lon(j,i), lat(j,i), and
  // lev(k). The vertical coordinate is represented by the coordinate variable lev(lev) and
  // the latitude and longitude coordinates are represented by the auxiliary coordinate
  // variables lat(yc,xc) and lon(yc,xc) which are identified by the coordinates attribute.
  //
  // Note that coordinate variables are also defined for the xc and yc dimensions. This
  // facilitates processing of this data by generic applications that don't recognize the
  // multidimensional latitude and longitude coordinates."

  NFmiPoint p0 =
      ((itsReqParams.datumShift == Datum::DatumShift::None) ? grid->GridToWorldXY(x0, y0)
                                                            : itsTargetWorldXYs(x0, y0));
  NFmiPoint pN = ((itsReqParams.datumShift == Datum::DatumShift::None)
                      ? grid->GridToWorldXY(xN - 1, yN - 1)
                      : itsTargetWorldXYs(xN - 1, yN - 1));

  storeProjectedAxes(p0, pN, range);

  latVar = addVariable("lat", ncFloat, itsYDim, itsXDim);
  lonVar = addVariable("lon", ncFloat, itsYDim, itsXDim);

  for (y = y0, n = 0; (y < yN); y += yStep)
    for (x = x0; (x < xN); x += xStep, n++)
    {
      const NFmiPoint p =
          ((itsReqParams.datumShift == Datum::DatumShift::None) ? grid->GridToLatLon(x, y)
                                                                : itsTargetLatLons(x, y));

      lat[n] = p.Y();
      lon[n] = p.X();
    }

  CHECK(latVar.putVar(lat), "Failed to store latitude(y,x) coordinates");
  CHECK(lonVar.putVar(lon), "Failed to store longitude(y,x) coordinates");
}

// ----------------------------------------------------------------------
/*!
 * \brief Store lat and lon coordinates of latlon querydata
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::storeLatLonCoordinates(const NFmiGrid* grid,
                                            const GridRange& range,
                                            NcVar& latVar,
                                            NcVar& lonVar)
{
  const size_t x0 = range.x0;
  const size_t y0 = range.y0;
  const size_t xN = range.xN;
  const size_t yN = range.yN;
  const size_t xStep = range.xStep;
  const size_t yStep = range.yStep;
  size_t x = 0;
  size_t y = 0;
  size_t n = 0;
  std::unique_ptr<double[]> latPtr(new double[itsNY]);
  std::unique_ptr<double[]> lonPtr(new double[itsNX]);
  double* lat = latPtr.get();
  double* lon = lonPtr.get();

  // latlon, grid defined as cartesian product of latitude and longitude axes
  //
  latVar = addCoordVariable("lat", itsNY, ncFloat, "latitude", "degrees_north", "Y", itsLatDim);
  lonVar = addCoordVariable("lon", itsNX, ncFloat, "longitude", "degrees_east", "X", itsLonDim);

  for (y = y0, n = 0; (y < yN); y += yStep, n++)
    lat[n] =
        ((itsReqParams.datumShift == Datum::DatumShift::None) ? grid->GridToLatLon(0, y).Y()
                                                              : itsTargetLatLons.y(0, y));

  for (x = x0, n = 0; (x < xN); x += xStep, n++)
    lon[n] =
        ((itsReqParams.datumShift == Datum::DatumShift::None) ? grid->GridToLatLon(x, 0).X()
                                                              : itsTargetLatLons.x(x, 0));

  CHECK(latVar.putVar(lat), "Failed to store latitude coordinates");
  CHECK(lonVar.putVar(lon), "Failed to store longitude coordinates");
}

// ----------------------------------------------------------------------
/*!
 * \brief Store rotated lat and lon coordinates of rotated latlon querydata
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::storeRotatedLatLonCoordinates(const NFmiGrid* grid,
                                                   const NFmiRotatedLatLonArea& area,
                                                   const GridRange& range,
                                                   NcVar& latVar,
                                                   NcVar& lonVar)
{
  const size_t x0 = range.x0;
  const size_t y0 = range.y0;
  const size_t xN = range.xN;
  const size_t yN = range.yN;
  const size_t xStep = range.xStep;
  const size_t yStep = range.yStep;
  size_t x = 0;
  size_t y = 0;
  size_t n = 0;
  std::unique_ptr<double[]> latPtr(new double[itsNY]);
  std::unique_ptr<double[]> lonPtr(new double[itsNX]);
  double* lat = latPtr.get();
  double* lon = lonPtr.get();

  // rotated latlon, grid defined as cartesian product of rotated latitude and longitude axes as
  // for grid data
  //
  latVar = addCoordVariable("lat", itsNY, ncFloat, "grid_latitude", "degrees", "Y", itsLatDim);
  lonVar = addCoordVariable("lon", itsNX, ncFloat, "grid_longitude", "degrees", "X", itsLonDim);

  // Without datum shift the rotated coordinates are interpolated between the rotated corners of
  // the area: converting latlons to rotated latlons is not exact

  auto rotatedLatLon = [&](size_t i, size_t j) -> NFmiPoint
  {
    if (itsReqParams.datumShift == Datum::DatumShift::None)
      return area.NFmiLatLonArea::ToLatLon(grid->GridToXY(i, j));
    return area.ToRotLatLon(itsTargetLatLons(i, j));
  };

  for (y = y0, n = 0; (y < yN); y += yStep, n++)
    lat[n] = rotatedLatLon(x0, y).Y();

  for (x = x0, n = 0; (x < xN); x += xStep, n++)
    lon[n] = rotatedLatLon(x, y0).X();

  CHECK(latVar.putVar(lat), "Failed to store rotated latitude coordinates");
  CHECK(lonVar.putVar(lon), "Failed to store rotated longitude coordinates");
}

// ----------------------------------------------------------------------
/*!
 * \brief Set metadata
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setGeometry(const Engine::Querydata::Q& q,
                                 const NFmiArea* area,
                                 const NFmiGrid* grid)
{
  try
  {
    // Conventions

    itsFile->putAtt("Conventions", "CF-1.6");
    itsFile->putAtt("title", "<title>");
    itsFile->putAtt("institution", "fmi.fi");
    itsFile->putAtt("source", "<producer>");

    // Time dimension

    addTimeDimension();

    // Level dimension

    addLevelDimension();

    // Set projection

    auto crsVar = addVariable("crs", ncShort);

    int classId = (itsReqParams.areaClassId != A_Native)
        ? (int)itsReqParams.areaClassId
        : area->ClassId();

    const auto* rotatedArea =
        ((classId == kNFmiRotatedLatLonArea) ? dynamic_cast<const NFmiRotatedLatLonArea*>(area)
                                             : nullptr);

    switch (classId)
    {
      case kNFmiLatLonArea:
        setLatLonGeometry(crsVar);
        break;
      case kNFmiRotatedLatLonArea:
        if (!rotatedArea)
          throw Fmi::Exception(BCP, "Internal error, rotated latlon area expected");
        setRotatedLatlonGeometry(crsVar, rotatedArea->SouthernPole());
        break;
      case kNFmiStereographicArea:
        setStereographicGeometry(crsVar, area);
        break;
      case kNFmiYKJArea:
        // A_TransverseMercator equals kNFmiYKJArea: a requested transverse mercator projection
        // such as EPSG:3067 has its own parameters, only native YKJ data is EPSG:2393
        if (itsResources.getGeometrySRS() != nullptr)
          setTransverseMercatorGeometry(crsVar);
        else
          setYKJGeometry(crsVar);
        break;
      case kNFmiLambertConformalConicArea:
        setLambertConformalGeometry(crsVar, area);
        break;
      case kNFmiGdalArea:
        setGdalGeometry(crsVar, area);
        break;
      default:
        throw Fmi::Exception(BCP, "Unsupported projection in input data");
    }

    // Store y/x and/or lat/lon dimensions and coordinate variables, cropping the grid if manual
    // cropping is set

    bool projected = ((classId != kNFmiLatLonArea) && (classId != kNFmiRotatedLatLonArea));

    size_t x0 = (itsCropping.cropped ? itsCropping.bottomLeftX : 0);
    size_t y0 = (itsCropping.cropped ? itsCropping.bottomLeftY : 0);
    GridRange range{x0,
                    y0,
                    (itsCropping.cropped ? (x0 + itsCropping.gridSizeX) : itsReqGridSizeX),
                    (itsCropping.cropped ? (y0 + itsCropping.gridSizeY) : itsReqGridSizeY),
                    (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].first : 1),
                    (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].second : 1)};

    NcVar latVar;
    NcVar lonVar;

    if (!grid)
      grid = &q->grid();

    if (projected)
      storeProjectedCoordinates(grid, range, latVar, lonVar);
    else if (rotatedArea)
      storeRotatedLatLonCoordinates(grid, *rotatedArea, range, latVar, lonVar);
    else
      storeLatLonCoordinates(grid, range, latVar, lonVar);

    if (rotatedArea)
    {
      latVar.putAtt("long_name", "latitude in rotated pole grid");
      lonVar.putAtt("long_name", "longitude in rotated pole grid");
    }
    else
    {
      latVar.putAtt("standard_name", "latitude");
      latVar.putAtt("long_name", "latitude");
      latVar.putAtt("units", "degrees_north");
      lonVar.putAtt("standard_name", "longitude");
      lonVar.putAtt("long_name", "longitude");
      lonVar.putAtt("units", "degrees_east");
    }

    // For YKJ spheroid is already set from epsg:2393

    if (rotatedArea)
      setSpheroidAndWKT(crsVar, rotatedLatLonSRS(*rotatedArea).get());
    else if (classId != kNFmiYKJArea)
      setSpheroidAndWKT(crsVar, itsResources.getGeometrySRS(), area->WKT());
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Store y, x and 2d (y,x) lat/lon coordinates of projected grid data
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::storeProjectedGridCoordinates(const T::Coordinate_vec& coords,
                                                   OGRSpatialReference* geometrySRS,
                                                   const GridRange& range,
                                                   NcVar& latVar,
                                                   NcVar& lonVar)
{
  const size_t xN = range.xN;
  const size_t yN = range.yN;
  const size_t xStep = range.xStep;
  const size_t yStep = range.yStep;
  size_t x = 0;
  size_t y = 0;
  size_t n = 0;
  std::unique_ptr<double[]> latPtr(new double[itsNY * itsNX]);
  std::unique_ptr<double[]> lonPtr(new double[itsNY * itsNX]);
  double* lat = latPtr.get();
  double* lon = lonPtr.get();

  // Store y, x and 2d (y,x) lat/lon coordinates.
  //
  // Note: NetCDF Climate and Forecast (CF) Metadata Conventions (Version 1.6, 5 December,
  // 2011):
  //
  //	 "T(k,j,i) is associated with the coordinate values lon(j,i), lat(j,i), and lev(k).
  //	  The vertical coordinate is represented by the coordinate variable lev(lev) and
  //	  the latitude and longitude coordinates are represented by the auxiliary coordinate
  //	  variables lat(yc,xc) and lon(yc,xc) which are identified by the coordinates
  //	  attribute.
  //
  //	  Note that coordinate variables are also defined for the xc and yc dimensions. This
  //	  facilitates processing of this data by generic applications that don't recognize
  //	  the multidimensional latitude and longitude coordinates."

  OGRSpatialReference llSRS;
  llSRS.CopyGeogCSFrom(geometrySRS);

  // Coordinates are geographic (lon,lat); force traditional GIS axis order so
  // the transform returns (easting,northing) instead of swapping the axes.
  llSRS.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
  geometrySRS->SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);

  OGRCoordinateTransformation *ct =
      itsResources.getCoordinateTransformation(&llSRS, geometrySRS);

  double xc[] = {coords[0].x(), coords[coords.size() - 1].x()};
  double yc[] = {coords[0].y(), coords[coords.size() - 1].y()};
  int pabSuccess[2];

  int status = ct->Transform(2, xc, yc, nullptr, pabSuccess);

  if (!(status && pabSuccess[0] && pabSuccess[1]))
    throw Fmi::Exception(BCP, "Failed to transform llbbox to bbox: " + itsGridMetaData.crs);

  NFmiPoint p0(xc[0], yc[0]);
  NFmiPoint pN(xc[1], yc[1]);

  storeProjectedAxes(p0, pN, range);

  latVar = addVariable("lat", ncFloat, itsYDim, itsXDim);
  lonVar = addVariable("lon", ncFloat, itsYDim, itsXDim);

  latVar.putAtt("standard_name", "latitude");
  latVar.putAtt("units", "degrees_north");
  lonVar.putAtt("standard_name", "longitude");
  lonVar.putAtt("units", "degrees_east");

  for (y = 0, n = 0; (y < yN); y += yStep)
    for (x = 0; (x < xN); x += xStep, n++)
    {
      auto c = (y * xN) + x;
      const NFmiPoint p(coords[c].x(), coords[c].y());

      lat[n] = p.Y();
      lon[n] = p.X();
    }

  CHECK(latVar.putVar(lat), "Failed to store latitude(y,x) coordinates");
  CHECK(lonVar.putVar(lon), "Failed to store longitude(y,x) coordinates");
}

namespace
{
// A coordinate variable must be monotonic. The longitudes of the grid points are -180...180:
// the longitudes of an axis across the antimeridian continue eastwards beyond 180 degrees,
// and an axis starting from the antimeridian starts from -180 degrees

void unwrapLongitudeAxis(double* lon, size_t n)
{
  for (size_t i = 1; (i < n); i++)
    if ((lon[i] - lon[i - 1]) < -180)
    {
      if (std::all_of(lon, lon + i, [](double value) { return (value >= 180); }))
        std::for_each(lon, lon + i, [](double& value) { value -= 360; });
      else
        std::for_each(lon + i, lon + n, [](double& value) { value += 360; });

      // An axis around the globe at most wraps once
      return;
    }
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Store lat and lon coordinates of latlon or rotated latlon grid data
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::storeLatLonGridCoordinates(const T::Coordinate_vec& coords,
                                                const GridRange& range,
                                                NcVar& latVar,
                                                NcVar& lonVar)
{
  const size_t xN = range.xN;
  const size_t yN = range.yN;
  const size_t xStep = range.xStep;
  const size_t yStep = range.yStep;
  size_t x = 0;
  size_t y = 0;
  size_t n = 0;
  std::unique_ptr<double[]> latPtr(new double[itsNY]);
  std::unique_ptr<double[]> lonPtr(new double[itsNX]);
  double* lat = latPtr.get();
  double* lon = lonPtr.get();

  // latlon or rotlatlon, grid defined as cartesian product of latitude and longitude axes

  const auto* latCoord = (itsGridMetaData.projType == T::GridProjectionValue::LatLon)
                             ? "latitude"
                             : "grid_latitude";
  const auto* latUnit = (itsGridMetaData.projType == T::GridProjectionValue::LatLon)
                            ? "degrees_north"
                            : "degrees";
  const auto* lonCoord = (itsGridMetaData.projType == T::GridProjectionValue::LatLon)
                             ? "longitude"
                             : "grid_longitude";
  const auto* lonUnit =
      (itsGridMetaData.projType == T::GridProjectionValue::LatLon) ? "degrees_east" : "degrees";

  latVar = addCoordVariable("lat", itsNY, ncFloat, latCoord, latUnit, "Y", itsLatDim);
  lonVar = addCoordVariable("lon", itsNX, ncFloat, lonCoord, lonUnit, "X", itsLonDim);

  if (itsGridMetaData.projType == T::GridProjectionValue::LatLon)
  {
    for (y = 0, n = 0; (y < yN); y += yStep, n++)
      lat[n] = coords[y * xN].y();

    for (x = 0, n = 0; (x < xN); x += xStep, n++)
      lon[n] = coords[x].x();

    unwrapLongitudeAxis(lon, n);
  }
  else
  {
    auto* rotLat = itsGridMetaData.rotLatitudes.get();
    auto* rotLon = itsGridMetaData.rotLongitudes.get();

    for (y = 0, n = 0; (y < yN); y += yStep, n++)
      lat[n] = rotLat[y * xN];

    for (x = 0, n = 0; (x < xN); x += xStep, n++)
      lon[n] = rotLon[x];
  }

  CHECK(latVar.putVar(lat), "Failed to store latitude coordinates");
  CHECK(lonVar.putVar(lon), "Failed to store longitude coordinates");
}

void NetCdfStreamer::setGridGeometry(const QueryServer::Query &gridQuery)
{
  try
  {
    // Conventions

    itsFile->putAtt("Conventions", "CF-1.6");
    itsFile->putAtt("title", "<title>");
    itsFile->putAtt("institution", "fmi.fi");
    itsFile->putAtt("source", "<producer>");

    // Ensemble dimension

    addEnsembleDimension();

    // Time dimension

    addTimeDimension();

    // Level dimension

    addLevelDimension();

    // Set projection

    OGRSpatialReference *geometrySRS = itsResources.getGeometrySRS();
    auto crsVar = addVariable("crs", ncShort);

    switch (itsGridMetaData.projType)
    {
      case T::GridProjectionValue::LatLon:
        setLatLonGeometry(crsVar);
        break;
      case T::GridProjectionValue::RotatedLatLon:
        setRotatedLatlonGeometry(
            crsVar, NFmiPoint(itsGridMetaData.southernPoleLon, itsGridMetaData.southernPoleLat));
        break;
      case T::GridProjectionValue::PolarStereographic:
        setStereographicGeometry(crsVar);
        break;
      case T::GridProjectionValue::Mercator:
        setMercatorGeometry(crsVar);
        break;
      case T::GridProjectionValue::LambertConformal:
        setLambertConformalGeometry(crsVar);
        break;
      case T::GridProjectionValue::TransverseMercator:
        setTransverseMercatorGeometry(crsVar);
        break;
      default:
        throw Fmi::Exception(BCP, "Unsupported projection in input data");
    }

    // Store y/x and/or lat/lon dimensions and coordinate variables

    bool projected = ((itsGridMetaData.projType != T::GridProjectionValue::LatLon) &&
                      (itsGridMetaData.projType != T::GridProjectionValue::RotatedLatLon));

    GridRange range{0,
                    0,
                    itsReqGridSizeX,
                    itsReqGridSizeY,
                    (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].first : 1),
                    (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].second : 1)};

    NcVar latVar;
    NcVar lonVar;

    auto coords = gridQuery.mQueryParameterList.front().mCoordinates;

    if (coords.size() != (itsReqGridSizeX * itsReqGridSizeY))
      throw Fmi::Exception(BCP,
                           "Number of coordinates (" + Fmi::to_string(coords.size()) +
                               ") and grid size (" + Fmi::to_string(itsReqGridSizeX) + "/" +
                               Fmi::to_string(itsReqGridSizeY) + ") mismatch");

    if (projected)
      storeProjectedGridCoordinates(coords, geometrySRS, range, latVar, lonVar);
    else
      storeLatLonGridCoordinates(coords, range, latVar, lonVar);

    latVar.putAtt("long_name", "latitude");
    lonVar.putAtt("long_name", "longitude");

    setSpheroidAndWKT(crsVar, geometrySRS);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get time period start time
 *
 */
// ----------------------------------------------------------------------

namespace
{
Fmi::DateTime getPeriodStartTime(const Fmi::DateTime &vt, long periodLengthInMinutes)
{
  try
  {
    Fmi::Date d = vt.date();
    Fmi::TimeDuration td = vt.time_of_day();
    long minutes = (td.hours() * 60) + td.minutes();

    if (((periodLengthInMinutes > 0) && (periodLengthInMinutes < 60) &&
         ((60 % periodLengthInMinutes) == 0)) ||
        (periodLengthInMinutes == 60) ||
        ((periodLengthInMinutes < DataStreamer::minutesInDay) &&
         ((DataStreamer::minutesInDay % periodLengthInMinutes) == 0)))
      if (minutes == 0)
        return Fmi::DateTime(d, Fmi::TimeDuration(0, -periodLengthInMinutes, 0));
      else if ((minutes % periodLengthInMinutes) != 0)
        return Fmi::DateTime(
            d, Fmi::TimeDuration(0, ((minutes / periodLengthInMinutes) * periodLengthInMinutes), 0));
      else
        return Fmi::DateTime(d, Fmi::TimeDuration(0, minutes - periodLengthInMinutes, 0));
    else if (periodLengthInMinutes == DataStreamer::minutesInDay)
      if (minutes == 0)
        return Fmi::DateTime(Fmi::DateTime(d, Fmi::TimeDuration(-1, 0, 0)).date());
      else
        return Fmi::DateTime(d);
    else if (periodLengthInMinutes == DataStreamer::minutesInMonth)
    {
      if ((d.day() == 1) && (minutes == 0))
        d = Fmi::DateTime(d, Fmi::TimeDuration(-1, 0, 0)).date();

      return Fmi::DateTime(Fmi::Date(d.year(), d.month(), 1));
    }
    else if (periodLengthInMinutes == DataStreamer::minutesInYear)
    {
      if ((d.month() == 1) && (d.day() == 1) && (minutes == 0))
        d = Fmi::DateTime(d, Fmi::TimeDuration(-1, 0, 0)).date();

      return Fmi::DateTime(Fmi::Date(d.year(), 1, 1));
    }

    throw Fmi::Exception(
        BCP, "Invalid time period length " + boost::lexical_cast<string>(periodLengthInMinutes));
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Add time bounds for aggregate data.
 *
 */
// ----------------------------------------------------------------------

NcDim NetCdfStreamer::addTimeBounds(long periodLengthInMinutes,
                                                       string &timeDimName)
{
  try
  {
    string pName(getPeriodName(periodLengthInMinutes));

    timeDimName = "time_" + pName;

    NcDim tDim = itsFile->getDim(timeDimName);

    if (not tDim.isNull())
      return tDim;

    // Add aggregate period length specific time dimension and variable

    NcVar tVar;
    tDim = addTimeDimension(periodLengthInMinutes, tVar);

    // Add time bounds dimension

    if (itsTimeBoundsDim.isNull())
      itsTimeBoundsDim = addDimension("time_bounds", 2);

    // Determine and store time bounds

    // The bounds must be in the unit of the time axis, which is minutes or hours depending on
    // the requested time step. For months and years the offsets are still counted with the data
    // time step, since the bounds are stored as whole numbers

    long boundsTimeStep = (((itsTimeAxisStep > 0) && (itsTimeAxisStep < minutesInDay))
                               ? itsTimeAxisStep
                               : itsDataTimeStep);

    // With a time axis in days the periods are not whole days: the bounds are then fractional
    // days stored as doubles

    const bool dayBounds = (itsTimeAxisStep == minutesInDay);

    auto timeIter = itsDataTimes.begin();
    Fmi::DateTime startTime = itsDataTimes.front().utc_time();
    Fmi::DateTime vt;
    std::vector<int> bounds(2 * itsTimeDim.getSize());
    std::vector<double> dbounds(2 * itsTimeDim.getSize());
    size_t i = 0;

    for (; (timeIter != itsDataTimes.end()); timeIter++)
    {
      // Period start time offset
      //
      vt = timeIter->utc_time();
      auto periodStart = getPeriodStartTime(vt, periodLengthInMinutes);

      if (dayBounds)
      {
        dbounds[i++] = (periodStart - startTime).total_seconds() / 86400.0;
        dbounds[i++] = (vt - startTime).total_seconds() / 86400.0;
      }
      else
      {
        bounds[i++] = getTimeOffset(periodStart, startTime, boundsTimeStep);

        // Validtime's offset

        bounds[i++] = getTimeOffset(vt, startTime, boundsTimeStep);
      }
    }

    string name("time_bounds_" + pName);

    auto timeBoundsVar = addVariable(
        name, (dayBounds ? NcType(ncDouble) : NcType(ncInt)), tDim, itsTimeBoundsDim);

    if (dayBounds)
      CHECK(timeBoundsVar.putVar(dbounds.data()), "Failed to store time bounds");
    else
      CHECK(timeBoundsVar.putVar(bounds.data()), "Failed to store time bounds");

    // Connect the bounds to the time variable

    tVar.putAtt("bounds", name);

    return tDim;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

namespace
{
// Find the parameter configuration index for radon parameter
std::size_t findRadonParamConfig(const ParamChangeTable &pTable, const std::string &radonParam)
{
  for (std::size_t i = 0; (i < pTable.size()); ++i)
    if (pTable[i].itsRadonName == radonParam)
      return i;

  throw Fmi::Exception(BCP, "Internal error: No netcdf configuration for parameter " + radonParam);
}

// Dimensions of a data variable; level dimension and ensemble dimension are omitted if not used
std::array<NcDim, 5> dataDimensions(const NcDim &ensembleDim,
                                    const NcDim &timeDim,
                                    const NcDim &levelDim,
                                    const NcDim &yOrLat,
                                    const NcDim &xOrLon)
{
  return {
      !ensembleDim.isNull() ? ensembleDim : NcDim(),  // Ensemble
      timeDim,                                        // Time dimension
      !levelDim.isNull() ? levelDim : yOrLat,         // Level or Y/lat
      !levelDim.isNull() ? yOrLat : xOrLon,           // Y/lat or X/lon dimension
      !levelDim.isNull() ? xOrLon : NcDim()           // X dimension or n/a
  };
}

// Find the parameter configuration index for querydata parameter. Preferring the entry
// with matching grid relativity, otherwise taking the only entry for the parameter.
// Returns the table size if there is no entry.
std::size_t findParamConfig(const ParamChangeTable &pTable,
                            signed long usedParId,
                            bool relative_uv)
{
  std::size_t i = 0;
  std::size_t j = 0;

  for (i = j = 0; i < pTable.size(); ++i)
    if (usedParId == pTable[i].itsWantedParam.GetIdent())
    {
      if (relative_uv == (pTable[i].itsGridRelative ? *pTable[i].itsGridRelative : false))
        break;
      if (j == 0)
        j = i + 1;
      else
        throw Fmi::Exception(BCP,
                             "Missing gridrelative configuration for parameter " +
                                 boost::lexical_cast<string>(usedParId));
    }

  if ((i >= pTable.size()) && (j > 0))
    i = j - 1;

  return i;
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Get the ensemble and level dimension of radon parameter
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::getRadonParamDimensions(const string &paramName,
                                             const vector<string> &paramParts,
                                             NcDim &ensembleDim,
                                             NcDim &levelDim)
{
  // Get ensemble dimension

  if (!itsEnsembleDim.isNull())
  {
    auto forecastType = getForecastType(paramName, paramParts);
    auto forecastNumber = getForecastNumber(paramName, paramParts);

    ensembleDim = getEnsembleDimension(forecastType, forecastNumber);
  }

  // Get level dimension

  if (!itsLevelDim.isNull())
  {
    string levelDimName;
    levelDim = getLevelDimension(paramName, levelDimName);
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Add data variable. The dimensions are ensemble (if used), time, level (if used)
 *        and y/lat and x/lon.
 */
// ----------------------------------------------------------------------

NcVar NetCdfStreamer::addDataVariable(const string &name,
                                      const NcDim *dimensions,
                                      bool hasEnsembleDim)
{
  const NcDim *dim = dimensions;

  if (!hasEnsembleDim)
    dim++;

  const NcDim& dim1 = *(dim++);
  const NcDim& dim2 = *(dim++);
  const NcDim& dim3 = *(dim++);
  const NcDim& dim4 = *(dim++);
  const NcDim dim5 = (hasEnsembleDim ? *dim : NcDim());

  return addVariable(name, ncFloat, dim1, dim2, dim3, dim4, dim5);
}

// ----------------------------------------------------------------------
/*!
 * \brief Add aggregate period length specific time dimension and time bounds for
 *        aggregate data. Use data period length if aggregate period length is not given.
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setAggregateTimeDimension(const ParamChangeItem &config,
                                               NcDim &timeDim,
                                               string &timeDimName)
{
  if ((!config.itsStepType.empty()) || (config.itsPeriodLengthMinutes > 0))
    timeDim = addTimeBounds(
        (config.itsPeriodLengthMinutes > 0) ? config.itsPeriodLengthMinutes : itsDataTimeStep,
        timeDimName);
}

// ----------------------------------------------------------------------
/*!
 * \brief Set data variable attributes
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::setDataVariableAttributes(NcVar &dataVar,
                                               const string &unit,
                                               const string &stdName,
                                               const string &longName,
                                               const string &cellMethods)
{
  float missingValue =
      (itsReqParams.dataSource == QueryData) ? kFloatMissing : gribMissingValue;

  dataVar.putAtt("units", unit);
  dataVar.putAtt("_FillValue", NcType::nc_FLOAT, missingValue);
  dataVar.putAtt("missing_value", NcType::nc_FLOAT, missingValue);
  dataVar.putAtt("grid_mapping", "crs");

  if (!stdName.empty())
    dataVar.putAtt("standard_name", stdName);

  if (!longName.empty())
    dataVar.putAtt("long_name", longName);

  if (!cellMethods.empty())
    dataVar.putAtt("cell_methods", cellMethods);

  if (!itsYDim.isNull())
    dataVar.putAtt("coordinates", "lat lon");
}

// ----------------------------------------------------------------------
/*!
 * \brief Add parameters
 *
 */
// ----------------------------------------------------------------------

bool NetCdfStreamer::hasParamVariable
    (const vector<string> &paramParts, const map<string, NcVar> &paramVariables)
{
  try
  {
    auto it = paramVariables.find(paramNameWithoutLevel(paramParts));

    if (it != paramVariables.end())
    {
      itsDataVars.push_back(it->second);
      return true;
    }

    return false;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void NetCdfStreamer::addParamVariable(const NcVar& var,
                                      const vector<string> &paramParts,
                                      map<string, NcVar> &paramVariables)
{
  try
  {
    paramVariables.insert(make_pair(paramNameWithoutLevel(paramParts), var));
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void NetCdfStreamer::addVariables(bool relative_uv)
{
  try
  {
    const ParamChangeTable &pTable = itsCfg.getParamChangeTable(false);
    NcDim &yOrLat = (!itsYDim.isNull() ? itsYDim : itsLatDim);
    NcDim &xOrLon = (!itsYDim.isNull() ? itsXDim : itsLonDim);
    map<string, NcVar> paramVariables;
    vector<string> paramParts;
    size_t nVars = 0;
    bool gridContent = (itsReqParams.dataSource == GridContent);

    for (auto it = itsDataParams.begin(); (it != itsDataParams.end()); it++)
    {
      // Note: when querying with radon parameter names (when gridContent is true) itsEnsembleDim
      // and/or itsLevelDim is set if any on the parameters has ensemble and/or level dimension
      // (created by addEnsembleDimensions() and addLevelDimensions()); ensemble and/or level
      // dimension may not exist for given parameter.
      //
      // With non-gridContent query all parameters have or have not ensemble and/or level dimension
      // as indicated by itsEnsembleDim and itsLevelDim; ensemble is not used with querydata source
      // (source = QueryData) but can exist when querying grid engine data using grid
      // mappings/details (source = GridMapping).

      auto ensembleDim = itsEnsembleDim;
      auto levelDim = itsLevelDim;

      NFmiParam theParam(it->number());
      string paramName;
      string stdName;
      string longName;
      string unit;
      string timeDimName = "time";
      size_t i = 0;

      signed long usedParId = theParam.GetIdent();

      if (gridContent)
      {
        // Check if netcdf variable already exists for the parameter

        paramName = it->name();
        itsQuery.parseRadonParameterName(paramName, paramParts);

        if (hasParamVariable(paramParts, paramVariables))
          continue;

        // Get param config index for the parameter

        i = findRadonParamConfig(pTable, paramParts.front());

        // Get ensemble and level dimension

        getRadonParamDimensions(paramName, paramParts, ensembleDim, levelDim);

        usedParId = ++nVars;
      }
      else
        i = findParamConfig(pTable, usedParId, relative_uv);

      auto dimensions = dataDimensions(ensembleDim, itsTimeDim, levelDim, yOrLat, xOrLon);

      string cellMethods;

      if (i < pTable.size())
      {
        paramName = pTable[i].itsWantedParam.GetName();
        stdName = pTable[i].itsStdName;
        longName = pTable[i].itsLongName;
        unit = pTable[i].itsUnit;

        setAggregateTimeDimension(pTable[i], dimensions[1], timeDimName);

        // Cell method for aggregate data

        if (!pTable[i].itsStepType.empty())
          cellMethods = (timeDimName + ": " + pTable[i].itsStepType);
      }
      else
        paramName = theParam.GetName();

      auto dataVar = addDataVariable(
          paramName + "_" + Fmi::to_string(usedParId), dimensions.data(), !ensembleDim.isNull());

      setDataVariableAttributes(dataVar, unit, stdName, longName, cellMethods);

      itsDataVars.push_back(dataVar);

      if (gridContent)
        // Store the netcdf variable for the parameter
        //
        addParamVariable(dataVar, paramParts, paramVariables);
    }

    itsVarIterator = itsDataVars.begin();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

namespace
{
// Scale a querydata value, missing values are kept as is
float scaledQueryDataValue(float value, const std::pair<float, float>& scaling)
{
  if (value != kFloatMissing)
    return (value + scaling.second) / scaling.first;
  return value;
}

// Scale a grid value unless it is from the grid content (already scaled). Missing values are
// replaced by the output missing value.
float scaledGridValue(float value,
                      bool gridContent,
                      const std::pair<float, float>& scaling,
                      float missingValue)
{
  if (value == ParamValueMissing)
    return missingValue;
  if (gridContent)
    return value;
  return (value + scaling.second) / scaling.first;
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief Get current parameter's/grid's scaled values, cropping the grid/values if
 *        manual cropping is set. Returns the grid offsets of the values too.
 */
// ----------------------------------------------------------------------

std::shared_ptr<float[]> NetCdfStreamer::getScaledParamValues(std::size_t& x0, std::size_t& y0)
{
  // Load scaled values into a continuous buffer, cropping the grid/values if manual cropping is
  // set
  //
  // Note: Using heap because buffer size might exceed stack size

  bool cropxy = (itsCropping.cropped && itsCropping.cropMan);
  x0 = (cropxy ? itsCropping.bottomLeftX : 0);
  y0 = (cropxy ? itsCropping.bottomLeftY : 0);
  size_t xN = (itsCropping.cropped ? (x0 + itsCropping.gridSizeX) : itsReqGridSizeX);
  size_t yN = (itsCropping.cropped ? (y0 + itsCropping.gridSizeY) : itsReqGridSizeY);
  size_t xStep = (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].first : 1);
  size_t yStep = (itsReqParams.gridStepXY ? (*(itsReqParams.gridStepXY))[0].second : 1);
  size_t x = 0;
  size_t y = 0;

  std::shared_ptr<float[]> values(new float[itsNY * itsNX]);

  int i = 0;

  if (itsReqParams.dataSource == QueryData)
  {
    for (y = y0; (y < yN); y += yStep)
      for (x = x0; (x < xN); x += xStep, i++)
        values[i] = scaledQueryDataValue(itsGridValues[x][y], *itsScalingIterator);
  }
  else
  {
    auto* const vVec = &(getValueListItem(itsGridQuery)->mValueVector);
    bool gridContent = (itsReqParams.dataSource == GridContent);

    for (y = y0; (y < yN); y += yStep)
      for (x = x0; (x < xN); x += xStep, i++)
      {
        auto c = (y * xN) + x;
        values[i] = scaledGridValue((*vVec)[c], gridContent, *itsScalingIterator, gribMissingValue);
      }
  }

  return values;
}

// ----------------------------------------------------------------------
/*!
 * \brief Skip variables for missing parameters if any
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::skipMissingParamVariables()
{
  if ((itsVarIterator == itsDataVars.begin()) && (itsParamIterator != itsDataParams.begin()))
    for (auto it_p = itsDataParams.begin(); (it_p != itsParamIterator); it_p++)
    {
      itsVarIterator++;

      if (itsVarIterator == itsDataVars.end())
        throw Fmi::Exception(BCP, "storeParamValues: internal: No more netcdf variables");
    }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get the ensemble and level dimension and the level index of the current
 *        radon parameter
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::getParamDimensions(netCDF::NcDim& ensembleDim,
                                        netCDF::NcDim& levelDim,
                                        int& levelIndex)
{
  vector<string> paramParts;
  itsQuery.parseRadonParameterName(itsParamIterator->name(), paramParts);

  if (!itsEnsembleDim.isNull())
  {
    // Get ensemble dimension

    auto forecastType = getForecastType(itsParamIterator->name(), paramParts);
    auto forecastNumber = getForecastNumber(itsParamIterator->name(), paramParts);

    ensembleDim = getEnsembleDimension(forecastType, forecastNumber);
  }

  if (!itsLevelDim.isNull())
  {
    // Get level dimension and index

    int level = getParamLevel(itsParamIterator->name(), paramParts);

    levelDim = getLevelDimAndIndex(itsParamIterator->name(), level, levelIndex);
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Store current parameter's/grid's values.
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::storeParamValues()
{
  try
  {
    // Load scaled values into a continuous buffer, cropping the grid/values if manual cropping is
    // set

    size_t x0 = 0;
    size_t y0 = 0;
    std::shared_ptr<float[]> values = getScaledParamValues(x0, y0);

    // Store the values for current parameter/[level/]validtime.
    //
    // First skip variables for missing parameters if any.
    //
    // Note: with querydata timeIndex was incremented after getting the data
    //       and ensemble dimension is not used

    auto timeIndex = itsTimeIndex - ((itsReqParams.dataSource == QueryData) ? 1 : 0);

    skipMissingParamVariables();

    // Note: when querying with radon parameter names (when gridContent is true) itsEnsembleDim
    // and/or itsLevelDim is set if any on the parameters has ensemble and/or level dimension
    // (created by addEnsembleDimensions() and addLevelDimensions()); ensemble and/or level
    // dimension may not exist for given parameter.
    //
    // With non-gridContent query all parameters have or have not ensemble and/or level dimension
    // as indicated by itsEnsembleDim and itsLevelDim; ensemble is not used with querydata source
    // (source = QueryData) but can exist when querying grid engine data using grid
    // mappings/details (source = GridMapping).

    auto ensembleDim = itsEnsembleDim;
    auto levelDim = itsLevelDim;
    bool gridContent = (itsReqParams.dataSource == GridContent);
    int levelIndex = itsLevelIndex;

    if (gridContent)
    {
      // The dimensions are searched from the file
      Spine::WriteLock lock(myFileOpenMutex);
      getParamDimensions(ensembleDim, levelDim, levelIndex);
    }

    const bool hasLevelDim = !levelDim.isNull();
    std::size_t nX = (long)itsNX;
    std::size_t nY = (long)itsNY;

    std::vector<std::size_t> offsets;
    std::vector<std::size_t> edges;

    // Ensemble dimension is always first, if it exists
    if (!ensembleDim.isNull())
    {
      offsets.push_back(0);
      edges.push_back(1);  // Ensemble dimension, edge length 1
    }

    // Time dimension is always after it or the first if ensemble is not used
    offsets.push_back(timeIndex);
    edges.push_back(1);  // Time dimension, edge length 1

    if (hasLevelDim)
    {
      offsets.push_back(levelIndex);
      edges.push_back(1);  // Level dimension, edge length 1
    }

    // The values have already been cropped: x0 and y0 are their offsets in the source
    // grid, the output grid starts from zero

    offsets.push_back(0);
    edges.push_back(nY);  // Y dimension, edge length nY

    offsets.push_back(0);
    edges.push_back(nX);  // X dimension, edge length nX

    {
      Spine::WriteLock lock(myFileOpenMutex);
      itsVarIterator->putVar(offsets, edges, values.get());
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Handle change of parameter
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::paramChanged(size_t nextParamOffset)
{
  try
  {
    // Note: Netcdf variables are created when first nonmissing querydata parameter is encountered

    if (!itsDataVars.empty())
    {
      for (size_t n = 0; (n < nextParamOffset); n++)
      {
        if (itsVarIterator != itsDataVars.end())
          itsVarIterator++;

        if ((itsVarIterator == itsDataVars.end()) && (itsParamIterator != itsDataParams.end()))
          throw Fmi::Exception(BCP, "paramChanged: internal: No more netcdf variables");
      }
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Load chunk of data; called by DataStreamer to get format specific chunk.
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::getDataChunk(Engine::Querydata::Q q,
                                  const NFmiArea *area,
                                  NFmiGrid *grid,
                                  int /* level */,
                                  const NFmiMetTime & /* mt */,
                                  NFmiDataMatrix<float> & /* values */,
                                  string &chunk)
{
  try
  {
    if (itsMetaFlag)
    {
      // NcFile metadata generation is not thread safe

      Spine::WriteLock lock(myFileOpenMutex);

      requireNcFile();

      // Set geometry and dimensions

      setGeometry(q, area, grid);

      // Add variables

      addVariables(q->isRelativeUV());

      itsMetaFlag = false;
    }

    // Data is loaded from 'values'; set nonempty chunk to indicate data is available.

    chunk = " ";
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Load chunk of grid data; called by DataStreamer to get format specific chunk.
 *
 */
// ----------------------------------------------------------------------

void NetCdfStreamer::getGridDataChunk(const QueryServer::Query& gridQuery,
                                      int /*level*/,
                                      const NFmiMetTime& /*mt*/,
                                      string& chunk)
{
  try
  {
    if (itsMetaFlag)
    {
      // NcFile metadata generation is not thread safe

      Spine::WriteLock lock(myFileOpenMutex);

      requireNcFile();

      // Set geometry and dimensions

      setGridGeometry(gridQuery);

      // Add variables

      addVariables(false);

      itsMetaFlag = false;
    }

    // Data is loaded from 'values'; set nonempty chunk to indicate data is available.

    chunk = " ";
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

}  // namespace Download
}  // namespace Plugin
}  // namespace SmartMet
