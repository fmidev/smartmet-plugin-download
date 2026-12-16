// Generator of the test grids stored from north to south (jScansPositively=0):
//
//   rll_ns.grib   GRIB1, rotated latlon, the south pole of the rotation at 30S 0E
//   pst_ns.grib   GRIB2, polar stereographic, 20 km cells
//   lcc_ns.grib   GRIB2, Lambert conformal, 20 km cells
//
// Each grid has 41 x 31 points. The value of a grid point is 100 * latitude + longitude of the
// point, so that a grid placed wrongly by a reader or a writer shows up as values which do not
// match the coordinates: for example the value is 5608 at 56N 8E.
//
// The coordinates are calculated by ecCodes for the same grid stored from south to north, and
// the rows are then written in the reverse order. The ecCodes iterator is not used for the grid
// stored from north to south: it places the rows of a projected grid northwards from the first
// grid point whatever the scanning direction is.
//
// The Earth of the GRIB2 grids is the sphere of GRIB1 (shapeOfTheEarth=0), which is the Earth
// of the geometries defined without the axes of the Earth (fmi_geometries_north_to_south.csv).
//
//   c++ -std=c++17 -o make_grids make_grids.cpp -leccodes -lfmt && ./make_grids .
//
// prints the first grid point of each grid for the geometry definitions.

#include <eccodes.h>
#include <fmt/format.h>

#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace
{
using Value = std::variant<long, double, std::string>;

struct Key
{
  std::string name;
  Value value;
};

struct Point
{
  double lat;
  double lon;
};

const long NX = 41;
const long NY = 31;

void check(int err, const std::string &what)
{
  if (err != 0)
    throw std::runtime_error(fmt::format("{}: {}", what, codes_get_error_message(err)));
}

void set(codes_handle *h, const Key &k)
{
  const char *n = k.name.c_str();
  if (const auto *l = std::get_if<long>(&k.value))
    check(codes_set_long(h, n, *l), k.name);
  else if (const auto *d = std::get_if<double>(&k.value))
    check(codes_set_double(h, n, *d), k.name);
  else
  {
    const auto &s = std::get<std::string>(k.value);
    size_t len = s.size();
    check(codes_set_string(h, n, s.c_str(), &len), k.name);
  }
}

codes_handle *newGrid(const std::string &sample, const std::vector<Key> &keys)
{
  codes_handle *h = codes_grib_handle_new_from_samples(nullptr, sample.c_str());
  if (h == nullptr)
    throw std::runtime_error("no ecCodes sample " + sample);

  for (const auto &k : keys)
    set(h, k);

  long edition = 0;
  check(codes_get_long(h, "edition", &edition), "edition");
  if (edition == 2)
    check(codes_set_long(h, "numberOfDataPoints", NX * NY), "numberOfDataPoints");

  std::vector<double> values(NX * NY, 0.0);
  check(codes_set_double_array(h, "values", values.data(), values.size()), "values");

  return h;
}

// The coordinates of the grid points in the storage order as ecCodes calculates them. The grid
// is written and read back: the iterator of a handle made from a sample does not see all the
// changes made to the handle.
std::vector<Point> coordinates(const std::string &sample, const std::vector<Key> &keys)
{
  const std::string file = "make_grids.tmp";

  codes_handle *h = newGrid(sample, keys);
  check(codes_write_message(h, file.c_str(), "w"), "write " + file);
  codes_handle_delete(h);

  FILE *in = fopen(file.c_str(), "rb");
  if (in == nullptr)
    throw std::runtime_error("cannot reopen " + file);
  int err = 0;
  h = codes_handle_new_from_file(nullptr, in, PRODUCT_GRIB, &err);
  check(err, "reopen " + file);
  fclose(in);
  remove(file.c_str());

  std::vector<Point> points;
  codes_iterator *it = codes_grib_iterator_new(h, 0, &err);
  check(err, "iterator");
  double lat = 0;
  double lon = 0;
  double value = 0;
  while (codes_grib_iterator_next(it, &lat, &lon, &value) != 0)
    points.push_back({lat, lon > 180 ? lon - 360 : lon});
  codes_grib_iterator_delete(it);
  codes_handle_delete(h);

  if (points.size() != static_cast<size_t>(NX * NY))
    throw std::runtime_error(fmt::format("{} points, expected {}", points.size(), NX * NY));

  return points;
}

// Writes the grid stored from north to south. The points are those of the grid stored from
// south to north.
void write(const std::string &file,
           const std::string &sample,
           const std::vector<Key> &keys,
           const std::vector<Point> &points)
{
  std::vector<double> values;
  for (long j = NY - 1; j >= 0; j--)
    for (long i = 0; i < NX; i++)
    {
      const auto &p = points[static_cast<size_t>(j * NX + i)];
      values.push_back(100 * p.lat + p.lon);
    }

  codes_handle *h = newGrid(sample, keys);
  check(codes_set_long(h, "bitsPerValue", 24), "bitsPerValue");
  check(codes_set_double_array(h, "values", values.data(), values.size()), "values");
  check(codes_write_message(h, file.c_str(), "w"), "write " + file);
  codes_handle_delete(h);
}

std::vector<Key> operator+(std::vector<Key> a, const std::vector<Key> &b)
{
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

// The first grid point of the rows from north to south
std::vector<Key> firstPoint(double lat, double lon, bool northToSouth)
{
  return {{"jScansPositively", northToSouth ? 0L : 1L},
          {"latitudeOfFirstGridPointInDegrees", lat},
          {"longitudeOfFirstGridPointInDegrees", lon}};
}

}  // namespace

int main(int argc, char *argv[])
{
  try
  {
    const std::string dir = (argc > 1 ? argv[1] : ".");

    // Temperature at 2 metres, valid at 2026-01-01 18:00
    const std::vector<Key> time = {{"dataDate", 20260101L},
                                   {"dataTime", 1200L},
                                   {"stepRange", std::string("6")}};
    const std::vector<Key> product1 = std::vector<Key>{{"table2Version", 1L},
                                                       {"indicatorOfParameter", 11L},
                                                       {"indicatorOfTypeOfLevel", 105L},
                                                       {"level", 2L}} +
                                      time;
    const std::vector<Key> product2 = std::vector<Key>{{"shapeOfTheEarth", 0L},
                                                       {"discipline", 0L},
                                                       {"parameterCategory", 0L},
                                                       {"parameterNumber", 0L},
                                                       {"typeOfFirstFixedSurface", 103L},
                                                       {"scaledValueOfFirstFixedSurface", 2L},
                                                       {"scaleFactorOfFirstFixedSurface", 0L}} +
                                      time;

    // ---- GRIB1 rotated latlon: steps of 0.25 degrees ----

    for (bool northToSouth : {false, true})
    {
      const std::vector<Key> grid = {{"Ni", NX},
                                     {"Nj", NY},
                                     {"jScansPositively", northToSouth ? 0L : 1L},
                                     {"latitudeOfFirstGridPointInDegrees", northToSouth ? 3.75 : -3.75},
                                     {"longitudeOfFirstGridPointInDegrees", 10.0},
                                     {"latitudeOfLastGridPointInDegrees", northToSouth ? -3.75 : 3.75},
                                     {"longitudeOfLastGridPointInDegrees", 20.0},
                                     {"iDirectionIncrementInDegrees", 0.25},
                                     {"jDirectionIncrementInDegrees", 0.25},
                                     {"latitudeOfSouthernPoleInDegrees", -30.0},
                                     {"longitudeOfSouthernPoleInDegrees", 0.0}};

      static std::vector<Point> points;

      if (!northToSouth)
        points = coordinates("rotated_ll_sfc_grib1", product1 + grid);
      else
        write(dir + "/rll_ns.grib", "rotated_ll_sfc_grib1", product1 + grid, points);
    }

    fmt::print("rll_ns: first grid point 10.000000 3.750000 (rotated coordinates)\n");

    // ---- GRIB2 polar stereographic: the bottom left corner at 6E 55N ----

    {
      const std::vector<Key> grid = {{"Nx", NX},
                                     {"Ny", NY},
                                     {"orientationOfTheGridInDegrees", 20.0},
                                     {"LaDInDegrees", 60.0},
                                     {"DxInMetres", 20000.0},
                                     {"DyInMetres", 20000.0}};
      const std::string sample = "polar_stereographic_sfc_grib2";

      const auto points = coordinates(sample, product2 + grid + firstPoint(55.0, 6.0, false));

      // The top left corner in microdegrees as it is stored
      const auto &tl = points[static_cast<size_t>((NY - 1) * NX)];
      const double lat = std::round(tl.lat * 1e6) / 1e6;
      const double lon = std::round(tl.lon * 1e6) / 1e6;

      write(dir + "/pst_ns.grib", sample, product2 + grid + firstPoint(lat, lon, true), points);

      fmt::print("pst_ns: first grid point {:.6f} {:.6f}\n", lon, lat);
    }

    // ---- GRIB2 Lambert conformal: tangent at 63.3N, the bottom left corner at 8E 56N ----

    {
      const std::vector<Key> grid = {{"gridDefinitionTemplateNumber", 30L},
                                     {"Nx", NX},
                                     {"Ny", NY},
                                     {"LoVInDegrees", 15.0},
                                     {"LaDInDegrees", 63.3},
                                     {"Latin1InDegrees", 63.3},
                                     {"Latin2InDegrees", 63.3},
                                     {"DxInMetres", 20000.0},
                                     {"DyInMetres", 20000.0}};
      const std::string sample = "GRIB2";

      const auto points = coordinates(sample, grid + product2 + firstPoint(56.0, 8.0, false));

      const auto &tl = points[static_cast<size_t>((NY - 1) * NX)];
      const double lat = std::round(tl.lat * 1e6) / 1e6;
      const double lon = std::round(tl.lon * 1e6) / 1e6;

      write(dir + "/lcc_ns.grib", sample, grid + product2 + firstPoint(lat, lon, true), points);

      fmt::print("lcc_ns: first grid point {:.6f} {:.6f}\n", lon, lat);
    }

    return 0;
  }
  catch (const std::exception &e)
  {
    fmt::print(stderr, "{}\n", e.what());
    return 1;
  }
}
