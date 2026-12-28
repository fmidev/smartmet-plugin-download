// ======================================================================
/*!
 * \brief SmartMet download service plugin; data streaming
 */
// ======================================================================

#pragma once

#include "Config.h"
#include "Query.h"
#include "Resources.h"
#include "Tools.h"
#include <engines/grid/ParameterDetails.h>
#include <engines/querydata/Q.h>
#include <engines/querydata/ValidTimeList.h>
#include <gis/CoordinateMatrix.h>
#include <grid-content/queryServer/definition/ParameterValues.h>
#include <grid-content/queryServer/definition/Query.h>
#include <grid-content/queryServer/definition/QueryParameter.h>
#include <grid-files/grid/Typedefs.h>
#include <macgyver/DateTime.h>
#include <newbase/NFmiDataMatrix.h>
#include <newbase/NFmiGlobals.h>
#include <newbase/NFmiLevelBag.h>
#include <newbase/NFmiLevelType.h>
#include <newbase/NFmiMetTime.h>
#include <newbase/NFmiParamDescriptor.h>
#include <newbase/NFmiParameterName.h>
#include <newbase/NFmiTimeDescriptor.h>
#include <newbase/NFmiVPlaceDescriptor.h>
#include <spine/HTTP.h>
#include <timeseries/OptionParsers.h>
#include <timeseries/TimeSeriesGenerator.h>
#include <cstddef>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>

class NFmiArea;
class NFmiGrid;
class NFmiLocationCache;
class NFmiQueryData;
class NFmiTimeCache;
class OGRCoordinateTransformation;
class OGRSpatialReference;
namespace SmartMet::Engine::Geonames
{
class Engine;
}  // namespace SmartMet::Engine::Geonames
namespace SmartMet::Engine::Grid
{
class Engine;
}  // namespace SmartMet::Engine::Grid
namespace SmartMet::Engine::Querydata
{
class Engine;
}  // namespace SmartMet::Engine::Querydata
namespace SmartMet::QueryServer
{
class ParameterMapping;
}  // namespace SmartMet::QueryServer
namespace SmartMet::T
{
class Attribute;
}  // namespace SmartMet::T

namespace SmartMet
{
namespace Plugin
{
namespace Download
{
// Data streaming
//

class DataStreamer : public Spine::HTTP::ContentStreamer
{
 public:
  static const long minutesInDay = 24 * 60;
  static const long minutesInMonth = 31 * minutesInDay;
  static const long minutesInYear = 365 * minutesInDay;

  DataStreamer(const Spine::HTTP::Request &req,
               const Config &config,
               const Query &query,
               const Producer &producer,
               const ReqParams &regParams);
  ~DataStreamer() override;

  void generateValidTimeList(const Engine::Querydata::Q &q,
                             Fmi::DateTime &oTime,
                             Fmi::DateTime &sTime,
                             Fmi::DateTime &eTime);

  void setMultiFile(bool multiFile) { itsMultiFile = multiFile; }
  void sortLevels();
  void setLevels();
  void insertLevelsInRange(const Query::Levels &theDataLevels);
  void setParams(const TimeSeries::OptionParsers::ParameterList &params, const Scaling &scaling);

  void setEngines(const Engine::Querydata::Engine *theQEngine,
                  const Engine::Grid::Engine *theGridEngine,
                  const Engine::Geonames::Engine *theGeoEngine);

  const Config &getConfig() const { return itsCfg; }
  bool hasRequestedData(const Producer &producer,
                        Fmi::DateTime &oTime,
                        Fmi::DateTime &sTime,
                        Fmi::DateTime &eTime);

  std::string getChunk() override = 0;

  // The corner cells of the output grid and the steps between its cells, in longitude and
  // latitude or in the projected coordinates of the crs
  struct GridCorners
  {
    NFmiPoint first;
    NFmiPoint last;
    double stepX = 0;
    double stepY = 0;
    std::string wkt;  // Empty for rotated latlon grids
  };

  // The output grid, known once the first grid has been loaded if
  // ReqParams::outputCornersNeeded is set
  const std::optional<GridCorners> &outputCorners() const { return itsOutputCorners; }

  // The first and the last time of the output, none if the data has no times
  std::optional<std::pair<Fmi::DateTime, Fmi::DateTime>> outputTimes() const;

  virtual void getDataChunk(Engine::Querydata::Q q,
                            const NFmiArea *area,
                            NFmiGrid *grid,
                            int level,
                            const NFmiMetTime &mt,
                            NFmiDataMatrix<float> &values,
                            std::string &chunk) = 0;

  virtual void getGridDataChunk(const QueryServer::Query &gridQuery,
                                int level,
                                const NFmiMetTime &mt,
                                std::string &chunk){
  }

 protected:
  void createQD(const NFmiGrid &g);
  void extractData(std::string &chunk);
  bool skipToFirstDataTime();
  void setCurrentParamQ(Engine::Querydata::Q& q, int& level, bool& exactLevel);
  void getExactLevelGridValues(const Engine::Querydata::Q& q,
                               NFmiGrid* grid,
                               bool nonNativeGrid,
                               const NFmiMetTime& mt);
  void getGridValues(const Engine::Querydata::Q& q,
                     NFmiGrid* grid,
                     bool nonNativeGrid,
                     bool exactLevel,
                     int level,
                     const NFmiMetTime& mt);
  virtual void paramChanged(size_t nextParamOffset = 1) {}

  // A copy, not a Request reference: /coverages passes a translated temporary request
  const std::string itsURI;

  const Config &itsCfg;
  Query itsQuery;
  ReqParams itsReqParams;
  Resources itsResources;
  const Producer &itsProducer;

  FmiDirection itsGridOrigo = kNoDirection;

  bool itsDoneFlag = false;
  NFmiDataMatrix<float> itsGridValues;
  unsigned int itsChunkLength;
  unsigned int itsMaxMsgChunks;

  bool itsMetaFlag = true;
  FmiLevelType itsLevelType = kFmiNoLevelType;  // Data level type; height level data with negative levels is stored
                              // as kFmiDepth
  FmiLevelType itsNativeLevelType = kFmiNoLevelType;  // Native data level type
  bool itsPositiveLevels = true;    // true if (depth) levels are positive
  Query::Levels itsDataLevels;
  std::list<int> itsSortedDataLevels;  // Levels in source data order (order needed for qd -output)

  BBoxCorners itsBoundingBox;               // Target projection latlon bounding box

  // Transformation from regular latlon coordinates to the crs of the grid data
  std::unique_ptr<OGRCoordinateTransformation, void (*)(OGRCoordinateTransformation *)>
      itsRegLLToGridCrs{nullptr, OGRCoordinateTransformation::DestroyCT};
  std::string itsRegLLToGridCrsName;        // The crs of the transformation

  Fmi::CoordinateMatrix itsSrcLatLons;      // Source grid latlons
  Fmi::CoordinateMatrix itsTargetLatLons;   // Target grid latlons
  Fmi::CoordinateMatrix itsTargetWorldXYs;  // Target grid projected coordinates
  std::size_t itsReqGridSizeX = 0;
  std::size_t itsReqGridSizeY = 0;
  std::size_t itsNX = 0;
  std::size_t itsNY = 0;
  double itsDX = 0;
  double itsDY = 0;

  struct Cropping
  {
    bool crop = false;     // Is cropping in use ?
    bool cropped = false;  // Is grid cropped ?
    bool cropMan = false;  // If set, crop data manually from the grid (CroppedValues() was not used
                           // to get the data)

    // For manual cropping:
    int bottomLeftX = 0, bottomLeftY = 0;      // Cropped grid bottom left x and y coordinate
    int topRightX = 0, topRightY = 0;          // Cropped grid top right x and y coordinate
    std::size_t gridSizeX = 0, gridSizeY = 0;  // Cropped grid x and y size
  };

  Cropping itsCropping;

  std::shared_ptr<NFmiQueryData> itsQueryData;

  TimeSeries::OptionParsers::ParameterList::const_iterator itsParamIterator;
  TimeSeries::OptionParsers::ParameterList itsDataParams;
  TimeSeries::TimeSeriesGenerator::LocalTimeList itsDataTimes;
  Scaling::const_iterator itsScalingIterator;

  long itsDataTimeStep = 0;
  std::size_t itsTimeIndex = 0;
  std::size_t itsLevelIndex = 0;
  std::size_t itsGridIndex = 0;

  Engine::Querydata::Q itsQ;    // Q for input querydata file
  Engine::Querydata::Q itsCPQ;  // Q for in-memory querydata object containing current parameter
  Fmi::DateTime itsOriginTime;
  Fmi::DateTime itsFirstDataTime;
  Fmi::DateTime itsLastDataTime;

  std::string getWKT(OGRSpatialReference *geometrySRS) const;
  std::string projectionWKT(int classId, bool projected, const NFmiArea *area);
  GridCorners querydataCorners(const Engine::Querydata::Q &q,
                               const NFmiArea *area,
                               const NFmiGrid *grid);
  void extractSpheroidFromGeom(OGRSpatialReference *geometrySRS,
                               const std::string &areaWKT,
                               std::string &ellipsoid,
                               double &radiusOrSemiMajor,
                               double &invFlattening,
                               const char *crsName = "crs");

 private:
  bool resetDataSet();
  GridCorners gridQueryCorners();

  void checkDataTimeStep(long timeStep = -1);

  void getBBox(const std::string &bbox);
  void getRegLLBBox(const Engine::Querydata::Q& q);
  void getBBox(const Engine::Querydata::Q& q,
               const NFmiArea &sourceArea,
               OGRSpatialReference &targetSRS);
  void getBBox(const Engine::Querydata::Q& q,
               const NFmiArea& sourceArea,
               OGRSpatialReference& targetSRS,
               OGRSpatialReference* targetLLSRS);
  void getRegLLBBox(const Engine::Querydata::Q& q,
                    const NFmiArea& sourceArea,
                    OGRSpatialReference& targetSRS);
  std::string getRegLLBBoxStr(const Engine::Querydata::Q& q,
                              const NFmiArea& sourceArea,
                              const std::string& projection);
  std::string getRegLLBBoxStr(const Engine::Querydata::Q& q);
  void getLLBBox(const Engine::Querydata::Q& q);

  void setSteppedGridSize();
  bool setRequestedGridSize(const NFmiArea &area,
                            std::size_t nativeGridSizeX,
                            std::size_t nativeGridSizeY);
  void setNativeGridResolution(const NFmiArea &nativeArea,
                               std::size_t nativeGridSizeX,
                               std::size_t nativeGridSizeY);
  void setCropping(const NFmiGrid &grid);

  void setTransformedCoordinates(const Engine::Querydata::Q& q, const NFmiArea* area);
  OGRSpatialReference* getQDGeogCS(const NFmiArea* area, OGRSpatialReference& qdProjectedSrs);
  const NFmiArea* getSourceAreaAndGridSize(const NFmiArea* area,
                                           const std::string& sourceProjection);
  bool getTargetCS(OGRSpatialReference& wgs84ProjectedSrs,
                   const OGRSpatialReference& qdProjectedSrs,
                   bool qdProjLL,
                   const std::string& sourceProjection);
  void transformGridCoordinates(OGRCoordinateTransformation* wgs84Pr2QDLLct,
                                OGRCoordinateTransformation* wgs84Pr2LLct,
                                bool qdProjLL,
                                bool wgs84ProjLL);
  void setTargetCellCoordinates(std::size_t x,
                                std::size_t y,
                                double xc,
                                double yc,
                                bool isCorner,
                                OGRCoordinateTransformation* wgs84Pr2LLct,
                                bool wgs84ProjLL);
  void coordTransform(const Engine::Querydata::Q& q, const NFmiArea* area);

  std::string getGridCenterBBoxStr() const;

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

  void interpolateCachedValues(const Engine::Querydata::Q& q,
                               const NFmiTimeCache& tc,
                               const NFmiMetTime* mt,
                               const GridRange& range,
                               std::size_t xs,
                               float* values);
  void rotateWindComponents(const Engine::Querydata::Q& q,
                            NFmiGrid& wantedGrid,
                            FmiParameterName id,
                            const GridRange& range,
                            std::size_t xs,
                            const float* uValues,
                            const float* vValues);
  void cachedRelativeWindValues(const Engine::Querydata::Q& q,
                                NFmiGrid& wantedGrid,
                                const NFmiTimeCache& tc,
                                const NFmiMetTime* mt,
                                FmiParameterName id,
                                const GridRange& range);
  // Result of matching a data level against a requested level
  enum class LevelMatch
  {
    Skip,  // Not a match, continue with the next data level
    Stop,  // Not a match, no later data level can match either
    Match  // Level is available or interpolatable
  };

  bool skipMissingParams(const Engine::Querydata::Q& q);
  LevelMatch matchDataLevel(int level, int queryLevel, bool first, const Producer& producer) const;
  bool hasRequestedLevel(const Engine::Querydata::Q& q, const Producer& producer) const;

  void cachedProjGridValues(const Engine::Querydata::Q& q,
                            NFmiGrid &wantedGrid,
                            const NFmiMetTime *mt);

  bool isLevelAvailable(const Engine::Querydata::Q& q, int &requestedLevel, bool &exactLevel) const;

  void createArea(const Engine::Querydata::Q& q,
                  const NFmiArea &nativeArea,
                  unsigned long nativeClassId,
                  std::size_t nativeGridSizeX,
                  std::size_t nativeGridSizeY);
  void selectNativeGridUsage(const Engine::Querydata::Q& q,
                             const NFmiArea &nativeArea,
                             unsigned long nativeClassId,
                             std::size_t nativeGridSizeX,
                             std::size_t nativeGridSizeY,
                             std::string &bboxStr);
  void createTargetArea(const Engine::Querydata::Q& q,
                        const std::string &projStr,
                        std::string &bboxStr);
  void createGrid(const NFmiArea &area,
                  std::size_t nativeGridSizeX,
                  std::size_t nativeGridSizeY,
                  bool interpolation);
  bool getAreaAndGrid(const Engine::Querydata::Q& q,
                      bool interpolation,
                      const NFmiArea **area,
                      NFmiGrid **grid);
  void checkRequestDataSize() const;
  void checkRequestDataSize(std::size_t gridCells,
                            std::size_t params,
                            std::size_t levels,
                            std::size_t times) const;

  NFmiLevelBag makeRequestedLevelBag(const Engine::Querydata::Q& q,
                                     bool levelInterpolation) const;
  NFmiLevelBag makeNativeLevelBag(const Engine::Querydata::Q& q, bool levelInterpolation) const;
  bool isPastLevel(float nativeLevel, int requestedLevel) const;
  void skipPrecedingRequestedLevels(std::list<int>::const_iterator& reqLevel,
                                    float nativeLevel,
                                    bool isNativeLevel) const;
  NFmiVPlaceDescriptor makeVPlaceDescriptor(const Engine::Querydata::Q& q,
                                            bool requestLevels = false,
                                            bool nativeLevels = false) const;
  NFmiParamDescriptor makeParamDescriptor(
      const Engine::Querydata::Q& q,
      const std::list<FmiParameterName> &currentParams = std::list<FmiParameterName>()) const;
  NFmiTimeDescriptor makeTimeDescriptor(const Engine::Querydata::Q& q,
                                        bool requestTimes = false,
                                        bool nativeTimes = false) const;

  Engine::Querydata::Q getCurrentParamQ(const std::list<FmiParameterName> &currentParams) const;

  void nextParam(const Engine::Querydata::Q& q);

  // data members

  TimeSeries::TimeSeriesGenerator::LocalTimeList::const_iterator itsTimeIterator;

  Scaling itsValScaling;

  std::optional<BBoxCorners> itsRegBoundingBox;
  std::optional<GridCorners> itsOutputCorners;
  BBoxCorners itsGridQueryCorners;  // Corners of the grid query result in the crs of the grid

  bool itsLevelRng = false;
  bool itsHeightRng = false;
  bool itsRisingLevels = false;
  bool itsProjectionChecked = false;
  bool itsUseNativeProj = false;
  bool itsUseNativeBBox = false;
  bool itsUseNativeGridSize = false;
  bool itsRetainNativeGridResolution = false;

  std::list<int>::const_iterator itsLevelIterator;

  const Engine::Querydata::Engine *itsQEngine = nullptr;
  const Engine::Grid::Engine *itsGridEngine = nullptr;
  const Engine::Geonames::Engine *itsGeoEngine = nullptr;

  std::string itsDataChunk;

  bool itsMultiFile = false;

  NFmiDataMatrix<NFmiLocationCache> itsLocCache;

  // Grid support
  //

  class GridMetaData
  {
   public:
    class GridIterator
    {
     public:
      GridIterator(GridMetaData* gM) : gridMetaData(gM) {}

      bool atEnd();
      bool hasData(T::GeometryId &geometryId, T::ParamLevelId &gridLevelType, int &level);
      GridIterator &nextParam();
      GridIterator &operator++();
      GridIterator operator++(int);

     private:
      bool init{true};
      GridMetaData *gridMetaData;
    };

    GridMetaData(DataStreamer* dS, std::string producerName, bool paramOrder)
        : producer(std::move(producerName)),

          queryOrderParam(paramOrder),
          dataStreamer(dS),
          gridIterator(this)
    {
    }

    std::string producer;
    std::string crs;                        // grid.crs/grid.original.crs
    T::GridProjection projType = 0;             // wkt PROJECTION or p4 EXTENSION
    std::string projection;                 //
    bool relativeUV{false};                 // QueryServer::Query grid.original.relativeUV
    std::optional<BBoxCorners> targetBBox;  // target projection native coordinate bbox
    double southernPoleLat = 0.0;                 // wkt p4 EXTENSION o_lat_p
    double southernPoleLon = 0.0;                 // wkt p4 EXTENSION o_lon_p
    std::unique_ptr<double[]> rotLongitudes;  // rotated coords for rotlat grid
    std::unique_ptr<double[]> rotLatitudes;   //

    using StringMapSet = std::map<std::string, std::set<std::string>>;
    using OriginTimeTimes = StringMapSet;
    using LevelOriginTimes = std::map<T::ParamLevel, OriginTimeTimes>;
    using GeometryLevels = std::map<T::GeometryId, LevelOriginTimes>;
    using ParamGeometries = std::map<std::string, GeometryLevels>;

    ParamGeometries paramGeometries;

    Fmi::DateTime originTime;      // Set if fixed (latest non-multifile or given) otime
    Fmi::DateTime gridOriginTime;  // otime of current grid (fixed or latest multifile)
    T::ForecastType forecastType = 0;
    T::ForecastNumber forecastNumber = 0;
    T::GeometryId geometryId = 0;
    StringMapSet originTimeParams;
    std::map<std::string, std::set<T::ParamLevel>> originTimeLevels;
    StringMapSet originTimeTimes;
    std::map<std::string, std::string> paramKeys;
    std::map<std::string, T::ParamLevelId> paramLevelIds;
    T::ParamLevelId paramLevelId{GridFmiLevelTypeNone};

    bool queryOrderParam;

    Fmi::DateTime selectGridLatestValidOriginTime();
    const std::string& getLatestOriginTime(Fmi::DateTime* originTime = nullptr,
                                           const Fmi::DateTime* validTime = nullptr) const;
    bool getDataTimeRange(const std::string &originTimeStr,
                          Fmi::DateTime &firstTime,
                          Fmi::DateTime &lastTime,
                          long &timeStep) const;
    std::shared_ptr<SmartMet::Engine::Querydata::ValidTimeList> getDataTimes(
        const std::string &originTimeStr) const;

    GridIterator &getGridIterator() { return gridIterator; }

   private:
    std::set<std::string> getLatestOriginTimes() const;
    bool isCommonOriginTime(const std::string &originTime) const;
    void eraseNewerOriginTimes(const std::string &originTime);

    DataStreamer *dataStreamer;  // To access chunking loop iterators
    GridIterator gridIterator;   //
  };

  void generateGridValidTimeList(Query &query,
                                 Fmi::DateTime &oTime,
                                 Fmi::DateTime &sTime,
                                 Fmi::DateTime &eTime);
  void setGridLevels(const Producer &producer, const Query &query);
  void getParameterDetailsFromContentData(
      const std::string &paramName, SmartMet::Engine::Grid::ParameterDetails_vec &parameterDetails);
  bool hasRequestedGridData(const Producer &producer,
                            Fmi::DateTime &oTime,
                            Fmi::DateTime &sTime,
                            Fmi::DateTime &eTime);
  void addGridParam(const Producer &producer,
                    const std::string &paramName,
                    const std::string &originTimeStr,
                    std::string &forecastType,
                    std::string &forecastNumber);
  bool isOtherGridParamDetail(const SmartMet::Engine::Grid::ParameterDetails &paramDetail,
                              const std::string &paramKey,
                              const std::string &forecastType,
                              const std::string &forecastNumber) const;
  bool addGridParamMappings(const Producer &producer,
                            const std::string &paramName,
                            const SmartMet::Engine::Grid::ParameterDetails &paramDetail,
                            const std::string &originTimeStr,
                            std::string &paramKey,
                            T::ParamLevelId &paramLevelId,
                            std::string &forecastType,
                            std::string &forecastNumber);
  bool acceptGridMapping(const Producer &producer,
                         const std::string &paramName,
                         const SmartMet::QueryServer::ParameterMapping &pm,
                         int level,
                         std::string &paramKey,
                         T::ParamLevelId paramLevelId,
                         FmiLevelType &mappingLevelType) const;
  void checkGridMappingLevelType(const std::string &paramName,
                                 const SmartMet::QueryServer::ParameterMapping &pm,
                                 T::ParamLevelId paramLevelId) const;
  void storeGridMappingTimes(const std::string &paramName,
                             const SmartMet::QueryServer::ParameterMapping &pm,
                             FmiLevelType mappingLevelType,
                             int level,
                             const std::string &originTime,
                             const std::set<std::string> &validTimes,
                             T::ParamLevelId &paramLevelId);
  bool isGridLevelRequested(const Producer &producer,
                            const Query &query,
                            FmiLevelType mappingLevelType,
                            int level) const;
  void buildGridQuery(SmartMet::QueryServer::Query& /*gridQuery*/,
                      T::ParamLevelId gridLevelType,
                      int level);
  void setGridQueryBBox(SmartMet::QueryServer::Query &gridQuery, bool nativeArea);
  void setGridQuerySize(SmartMet::QueryServer::Query &gridQuery);
  void checkGridQueryDataSize() const;
  void setGridQueryTimes(SmartMet::QueryServer::Query &gridQuery) const;
  void setGridQueryCrs(SmartMet::QueryServer::Query &gridQuery,
                       bool nativeArea,
                       bool nativeResolution) const;
  SmartMet::QueryServer::QueryParameter makeGridQueryParameter(const std::string &paramName,
                                                               T::ParamLevelId gridLevelType,
                                                               int &level) const;
  void getGridSizeByResolution(size_t &gridSizeX, size_t &gridSizeY) const;
  void getGridLLBBox();
  std::string getGridLLBBoxStr();
  void setGridSize(size_t gridSizeX, size_t gridSizeY);
  void getGridBBox();
  void getGridBBoxFromUserBBox();
  void getGridProjection(const QueryServer::Query &gridQuery);
  const T::Attribute *getGridCrsAttribute(const QueryServer::Query &gridQuery,
                                          const char *&attr,
                                          std::unique_ptr<T::Attribute> &crsPtr) const;
  T::GridProjection getProjectedGridProjection(const OGRSpatialReference &srs,
                                               const char *attr,
                                               const std::string &crs);
  void setRotatedPole(const char *p4Extension, const std::string &crs);
  void regLLToGridCrs(size_t count, double *x, double *y);
  void regLLToGridRotatedCoords(const QueryServer::Query &gridQuery);
  void getGridOrigo(const QueryServer::Query &gridQuery);
  bool setDataTimes(const QueryServer::Query &gridQuery);
  bool getGridQueryInfo(const QueryServer::Query &gridQuery);
  void getGridQueryBBox(const QueryServer::Query &gridQuery);
  void getGridQuerySize(const QueryServer::Query &gridQuery, std::size_t numValues);
  std::size_t bufferIndex() const;
  void extractGridData(std::string &chunk);

 protected:
  static const long gribMissingValue = 9999;

  GridMetaData itsGridMetaData;
  QueryServer::Query itsGridQuery;

  QueryServer::ParameterValues_sptr getValueListItem(const QueryServer::Query &gridQuery) const;
};

}  // namespace Download
}  // namespace Plugin
}  // namespace SmartMet
