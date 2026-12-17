// Generator of the polar stereographic test grids around the poles and across the antimeridian:
//
//   north_pole.grib     the North Pole in the middle of the grid, 100 km cells
//   south_pole.grib     the South Pole in the middle of the grid, 100 km cells
//   antimeridian.grib   from 170E 60N across the antimeridian, 50 km cells
//
// Each grid is a GRIB2 grid of 20 x 20 points stored along the positive x and y axes of the
// projection. The poles are in the middle of the grids between the grid points: the longitude
// of a pole is not defined. The value of a grid point is 100 * latitude + longitude of the
// point (-180...180), so that a grid placed wrongly by a reader or a writer shows up as values
// which do not match the coordinates.
//
// The coordinates are calculated by ecCodes. The Earth of the grids is the sphere of GRIB1
// (shapeOfTheEarth=0), which is the Earth of the geometries defined without the axes of the
// Earth (fmi_geometries_polar.csv).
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

const long N = 20;                     // the grids have N x N points
const double EARTH_RADIUS = 6367470;   // shapeOfTheEarth=0
const double PI = 3.14159265358979323846;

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

codes_handle *newGrid(const std::vector<Key> &keys)
{
  codes_handle *h = codes_grib_handle_new_from_samples(nullptr, "polar_stereographic_sfc_grib2");
  if (h == nullptr)
    throw std::runtime_error("no ecCodes sample polar_stereographic_sfc_grib2");

  for (const auto &k : keys)
    set(h, k);

  check(codes_set_long(h, "numberOfDataPoints", N * N), "numberOfDataPoints");

  std::vector<double> values(N * N, 0.0);
  check(codes_set_double_array(h, "values", values.data(), values.size()), "values");

  return h;
}

// The values of the grid points in the storage order from the coordinates calculated by ecCodes.
// The grid is written and read back: the iterator of a handle made from a sample does not see
// all the changes made to the handle.
std::vector<double> values(const std::vector<Key> &keys)
{
  const std::string file = "make_grids.tmp";

  codes_handle *h = newGrid(keys);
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

  std::vector<double> result;
  codes_iterator *it = codes_grib_iterator_new(h, 0, &err);
  check(err, "iterator");
  double lat = 0;
  double lon = 0;
  double value = 0;
  while (codes_grib_iterator_next(it, &lat, &lon, &value) != 0)
    result.push_back(100 * lat + (lon > 180 ? lon - 360 : lon));
  codes_grib_iterator_delete(it);
  codes_handle_delete(h);

  if (result.size() != static_cast<size_t>(N * N))
    throw std::runtime_error(fmt::format("{} points, expected {}", result.size(), N * N));

  return result;
}

void write(const std::string &file, const std::vector<Key> &keys)
{
  const auto v = values(keys);

  codes_handle *h = newGrid(keys);
  check(codes_set_long(h, "bitsPerValue", 24), "bitsPerValue");
  check(codes_set_double_array(h, "values", v.data(), v.size()), "values");
  check(codes_write_message(h, file.c_str(), "w"), "write " + file);
  codes_handle_delete(h);
}

std::vector<Key> operator+(std::vector<Key> a, const std::vector<Key> &b)
{
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

// The grid: the first grid point in microdegrees as it is stored, the cell size and the
// latitude where the cell size is true, which also tells the pole of the projection
std::vector<Key> grid(double lat, double lon, double orientation, double cell, double trueLat)
{
  return {{"Nx", N},
          {"Ny", N},
          {"projectionCentreFlag", trueLat < 0 ? 128L : 0L},
          {"orientationOfTheGridInDegrees", orientation},
          {"LaDInDegrees", trueLat},
          {"DxInMetres", cell},
          {"DyInMetres", cell},
          {"iScansNegatively", 0L},
          {"jScansPositively", 1L},
          {"latitudeOfFirstGridPointInDegrees", std::round(lat * 1e6) / 1e6},
          {"longitudeOfFirstGridPointInDegrees", std::round((lon < 0 ? lon + 360 : lon) * 1e6) / 1e6}};
}

// The latitude at the given distance from the North Pole on the projection plane, when the
// scale is true at 60N
double northernLatitude(double distance)
{
  const double t = distance / (EARTH_RADIUS * (1 + std::sin(60 * PI / 180)));
  return 90 - 2 * std::atan(t) * 180 / PI;
}

}  // namespace

int main(int argc, char *argv[])
{
  try
  {
    const std::string dir = (argc > 1 ? argv[1] : ".");

    // Temperature at 2 metres, valid at 2026-01-01 18:00
    const std::vector<Key> product = {{"shapeOfTheEarth", 0L},
                                      {"discipline", 0L},
                                      {"parameterCategory", 0L},
                                      {"parameterNumber", 0L},
                                      {"typeOfFirstFixedSurface", 103L},
                                      {"scaledValueOfFirstFixedSurface", 2L},
                                      {"scaleFactorOfFirstFixedSurface", 0L},
                                      {"dataDate", 20260101L},
                                      {"dataTime", 1200L},
                                      {"stepRange", std::string("6")}};

    // The poles are in the middle of grids of 20 x 20 points of 100 km cells: the first grid
    // point is 950 km from the pole along both the axes of the projection plane

    const double cell = 100000;
    const double corner = (N - 1) * cell / 2;
    const double lat = northernLatitude(std::sqrt(2.0) * corner);

    // ---- The North Pole: the y axis points along the meridian 180 ----

    write(dir + "/north_pole.grib", product + grid(lat, -45, 0, cell, 60));
    fmt::print("north_pole: first grid point {:.6f} {:.6f}\n", -45.0, lat);

    // ---- The South Pole: the y axis points along the meridian 0 ----

    write(dir + "/south_pole.grib", product + grid(-lat, -135, 0, cell, -60));
    fmt::print("south_pole: first grid point {:.6f} {:.6f}\n", -135.0, -lat);

    // ---- Across the antimeridian: the orientation of the grid is the antimeridian ----

    write(dir + "/antimeridian.grib", product + grid(60, 170, 180, cell / 2, 60));
    fmt::print("antimeridian: first grid point {:.6f} {:.6f}\n", 170.0, 60.0);

    return 0;
  }
  catch (const std::exception &e)
  {
    fmt::print(stderr, "{}\n", e.what());
    return 1;
  }
}
