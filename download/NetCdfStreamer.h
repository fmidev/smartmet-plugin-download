// ======================================================================
/*!
 * \brief SmartMet download service plugin; netcdf streaming
 */
// ======================================================================

#pragma once

#include "Config.h"
#include "DataStreamer.h"
#include <engines/querydata/Q.h>
#include <grid-files/grid/Typedefs.h>
#include <newbase/NFmiLevelType.h>
#include <newbase/NFmiPoint.h>
#include <cstddef>
#include <fstream>
#include <list>
#include <map>
#include <memory>
#include <ncDim.h>
#include <ncType.h>
#include <ncVar.h>
#include <set>
#include <string>
#include <vector>

class NFmiArea;
class NFmiGrid;
class NFmiRotatedLatLonArea;
class OGRSpatialReference;
namespace SmartMet::Plugin::Download
{
class Query;
struct ParamChangeItem;
struct Producer;
struct ReqParams;
}  // namespace SmartMet::Plugin::Download
namespace SmartMet::QueryServer
{
class Query;
}  // namespace SmartMet::QueryServer
namespace SmartMet::Spine::HTTP
{
class Request;
}  // namespace SmartMet::Spine::HTTP
namespace netCDF
{
class NcFile;
}  // namespace netCDF

namespace SmartMet
{
namespace Plugin
{
namespace Download
{
class NetCdfStreamer : public DataStreamer
{
 public:
  NetCdfStreamer(const Spine::HTTP::Request &req,
                 const Config &config,
                 const Query &query,
                 const Producer &producer,
                 const ReqParams &reqParams);
  ~NetCdfStreamer() override;
  NetCdfStreamer(const NetCdfStreamer&) = delete;
  NetCdfStreamer& operator=(const NetCdfStreamer&) = delete;

  // Remove temporary files left behind by server processes which no longer run
  static void removeStaleTemporaryFiles(const std::string &theDirectory);

  std::string getChunk() override;

  void getDataChunk(Engine::Querydata::Q q,
                    const NFmiArea* area,
                    NFmiGrid* grid,
                    int level,
                    const NFmiMetTime& mt,
                    NFmiDataMatrix<float>& values,
                    std::string& chunk) override;

  // Grid support
  //

  void getGridDataChunk(const QueryServer::Query& gridQuery,
                        int /*level*/,
                        const NFmiMetTime& /*mt*/,
                        std::string& chunk) override;

 private:
  void loadFile();
  NetCdfStreamer() = delete;
  void requireNcFile();

  std::string itsFilename;
  std::unique_ptr<netCDF::NcFile> itsFile;
  std::ifstream itsStream;
  bool itsLoadedFlag;

  // Note: netcdf file object owns dimensions and variables (could use plain pointers instead of
  // shared_ptr:s)

  netCDF::NcDim itsEnsembleDim, itsTimeDim, itsTimeBoundsDim, itsLevelDim, itsYDim,
      itsXDim, itsLatDim, itsLonDim;
  netCDF::NcVar itsTimeVar;
  std::vector<int> itsTimeValues;
  long itsTimeAxisStep = 0;  // The time step the unit of the time axis was chosen with

  std::list<netCDF::NcVar>::iterator itsVarIterator;
  std::list<netCDF::NcVar> itsDataVars;

  using DimensionLevels = std::map<std::string, std::set<int>>;
  DimensionLevels itsDimensionLevels;
  using LevelDimensions = std::map<std::string, std::string>;
  LevelDimensions itsLevelDimensions;

  netCDF::NcDim addDimension(const std::string &dimName, long dimSize);
  netCDF::NcVar addVariable(const std::string &varName,
                            const netCDF::NcType& dataType,
                            const netCDF::NcDim& dim1 = netCDF::NcDim(),
                            const netCDF::NcDim& dim2 = netCDF::NcDim(),
                            const netCDF::NcDim& dim3 = netCDF::NcDim(),
                            const netCDF::NcDim& dim4 = netCDF::NcDim(),
                            const netCDF::NcDim& dim5 = netCDF::NcDim());
  netCDF::NcVar addCoordVariable(const std::string &dimName,
                                 long dimSize,
                                 const netCDF::NcType& dataType,
                                 const std::string& stdName,
                                 const std::string& unit,
                                 const std::string& axisType,
                                 netCDF::NcDim &dim);

  std::string getEnsembleDimensionName(
      T::ForecastType forecastType, T::ForecastNumber forecastNumber) const;
  netCDF::NcDim getEnsembleDimension(
      T::ForecastType forecastType, T::ForecastNumber forecastNumber,
      std::string &ensembleDimensionName) const;
  netCDF::NcDim getEnsembleDimension(
      T::ForecastType forecastType, T::ForecastNumber forecastNumber) const;
  void addEnsembleDimensions();
  void addEnsembleDimension();
  void addTimeDimension();
  netCDF::NcDim addTimeDimension(long periodLengthInMinutes,
                                 netCDF::NcVar &tVar);
  void getLevelTypeAttributes(FmiLevelType levelType,
                              std::string &name,
                              std::string &positive,
                              std::string &unit) const;
  netCDF::NcDim getLevelDimension(
      const std::string &paramName, std::string &levelDimName) const;
  netCDF::NcDim getLevelDimAndIndex(
      const std::string &paramName, int paramLevel, int &levelIndex) const;
  void addLevelDimensions();
  void addLevelDimension();

  void setSpheroidAndWKT(const netCDF::NcVar &crsVar,
                         OGRSpatialReference *geometrySRS,
                         const std::string &areaWKT = "");

  void setLatLonGeometry(const netCDF::NcVar &crsVar);
  void setRotatedLatlonGeometry(const netCDF::NcVar &crsVar, const NFmiPoint &southernPole);
  void setStereographicGeometry(const netCDF::NcVar &crsVar,
                                const NFmiArea *area = nullptr);
  void setMercatorGeometry(const netCDF::NcVar &crsVar);
  void setTransverseMercatorGeometry(const netCDF::NcVar &crsVar);
  void setYKJGeometry(const netCDF::NcVar &crsVar);
  void setLambertConformalGeometry(const netCDF::NcVar &crsVar,
                                   const NFmiArea *area = nullptr);
  void setGdalGeometry(const netCDF::NcVar &crsVar, const NFmiArea *area);
  void setGeometry(const Engine::Querydata::Q& q, const NFmiArea *area, const NFmiGrid *grid);

  // Output grid index range and steps
  struct GridRange
  {
    std::size_t x0;
    std::size_t y0;
    std::size_t xN;
    std::size_t yN;
    std::size_t xStep;
    std::size_t yStep;
  };

  void storeProjectedAxes(const NFmiPoint &p0, const NFmiPoint &pN, const GridRange &range);
  void storeProjectedCoordinates(const NFmiGrid *grid,
                                 const GridRange &range,
                                 netCDF::NcVar &latVar,
                                 netCDF::NcVar &lonVar);
  void storeLatLonCoordinates(const NFmiGrid *grid,
                              const GridRange &range,
                              netCDF::NcVar &latVar,
                              netCDF::NcVar &lonVar);
  void storeRotatedLatLonCoordinates(const NFmiGrid *grid,
                                     const NFmiRotatedLatLonArea &area,
                                     const GridRange &range,
                                     netCDF::NcVar &latVar,
                                     netCDF::NcVar &lonVar);
  void storeProjectedGridCoordinates(const T::Coordinate_vec &coords,
                                     OGRSpatialReference *geometrySRS,
                                     const GridRange &range,
                                     netCDF::NcVar &latVar,
                                     netCDF::NcVar &lonVar);
  void storeLatLonGridCoordinates(const T::Coordinate_vec &coords,
                                  const GridRange &range,
                                  netCDF::NcVar &latVar,
                                  netCDF::NcVar &lonVar);

  netCDF::NcDim addTimeBounds(long periodLengthInMinutes, std::string &timeDimName);

  bool hasParamVariable(const std::vector<std::string> &paramParts,
                        const std::map<std::string, netCDF::NcVar> &paramVariables);
  void addParamVariable(const netCDF::NcVar& var,
                        const std::vector<std::string> &paramParts,
                        std::map<std::string, netCDF::NcVar> &paramVariables);
  void addVariables(bool relative_uv);
  void getRadonParamDimensions(const std::string &paramName,
                               const std::vector<std::string> &paramParts,
                               netCDF::NcDim &ensembleDim,
                               netCDF::NcDim &levelDim);
  void setAggregateTimeDimension(const ParamChangeItem &config,
                                 netCDF::NcDim &timeDim,
                                 std::string &timeDimName);
  netCDF::NcVar addDataVariable(const std::string &name,
                                const netCDF::NcDim *dimensions,
                                bool hasEnsembleDim);
  void setDataVariableAttributes(netCDF::NcVar &dataVar,
                                 const std::string &unit,
                                 const std::string &stdName,
                                 const std::string &longName,
                                 const std::string &cellMethods);

  void storeParamValues();
  std::shared_ptr<float[]> getScaledParamValues(std::size_t& x0, std::size_t& y0);
  void skipMissingParamVariables();
  void getParamDimensions(netCDF::NcDim& ensembleDim, netCDF::NcDim& levelDim, int& levelIndex);

  void paramChanged(size_t nextParamOffset = 1) override;

  // Grid support
  //

  void setGridGeometry(const QueryServer::Query &gridQuery);
};

}  // namespace Download
}  // namespace Plugin
}  // namespace SmartMet
