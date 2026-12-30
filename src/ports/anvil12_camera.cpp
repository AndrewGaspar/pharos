#include "ports/anvil12_camera.h"

namespace anvil12::camera {
namespace {
double reach(const Vec& eye) { return std::abs(eye[0]) + std::abs(eye[1]) + std::abs(eye[2]); }

struct Test {
  const float* v;
  const Vec& eye;
  double close = slack(eye);

  // How far the plane or matrix row n.xyz, w passes from the eye; negative if it doesn't pass through it.
  double through(double x, double y, double z, double w) const {
    const double sum = std::abs(x * eye[0] + y * eye[1] + z * eye[2] + w);
    if (!(sum < 200 * close) || w == 0) return -1;  // nearly everything ends here, not-a-number too
    const double size = std::sqrt(x * x + y * y + z * z);
    if (size < .02 || size > 200) return -1;
    const double off = sum / std::max(size, 1.);
    return off < close ? off : -1;
  }
  double row(size_t i) const { return through(v[i], v[i + 1], v[i + 2], v[i + 3]); }
  double column(size_t i, int r) const { return through(v[i + r], v[i + 4 + r], v[i + 8 + r], v[i + 12 + r]); }
  double same(double x, double y, double z) const {
    const double a = std::abs(x - eye[0]), b = std::abs(y - eye[1]), c = std::abs(z - eye[2]);
    return a < close && b < close && c < close ? std::max({a, b, c}) : -1;
  }
  static double size(const float* p) { return std::abs(p[0]) + std::abs(p[1]) + std::abs(p[2]); }
  static bool unit(const float* p) {
    return std::abs(double(p[0]) * p[0] + double(p[1]) * p[1] + double(p[2]) * p[2] - 1) < 1e-3;
  }

  // The kind found at vec4 `i`, how many vec4s it covers and how far off it is.
  bool at(size_t i, size_t left, Field& f, double& off) const {
    auto found = [&](Kind kind, int vectors, double distance) {
      f = {uint32_t(i), kind, uint8_t(vectors), false}, off = distance;
      return true;
    };
    if (left >= 8 && row(i) >= 0 && row(i + 4) >= 0) {
      const double pair = std::max(row(i), row(i + 4));
      // A view-projection: its depth row runs along the view and passes near the eye, not through it.
      if (left >= 16 && row(i + 12) >= 0) return found(Kind::rows, 4, std::max(pair, row(i + 12)));
      if (left >= 12 && row(i + 8) >= 0) return found(Kind::rows, 3, std::max(pair, row(i + 8)));
      if (unit(v + i) && unit(v + i + 4)) return found(Kind::rows, 2, pair);
    }
    // A side plane between others. A matrix's row can't get here: its neighbours would have matched.
    if (unit(v + i) && row(i) >= 0) return found(Kind::rows, 1, row(i));
    if (left >= 16 && column(i, 0) >= 0 && column(i, 1) >= 0 && (column(i, 2) >= 0 || column(i, 3) >= 0))
      return found(Kind::columns, 4, std::max({column(i, 0), column(i, 1), column(i, 2), column(i, 3)}));
    if (left >= 12)
      if (const double d = same(v[i + 3], v[i + 7], v[i + 11]); d >= 0) return found(Kind::place, 3, d);
    // The point at the far (or infinite) end of the picture's middle, or the eye itself, scaled.
    auto scaled = [&](double x, double y, double z, double w) {
      if (!(std::abs(x - eye[0] * w) <= close * std::abs(w)) || !(std::abs(w) > 1e-6 && std::abs(w) < 1e6)) return -1.;
      return same(x / w, y / w, z / w);
    };
    if (left >= 16) {
      if (const double d = scaled(v[i + 2], v[i + 6], v[i + 10], v[i + 14]); d >= 0) return found(Kind::unproject, 4, d);
      if (const double d = scaled(v[i + 8], v[i + 9], v[i + 10], v[i + 11]); d >= 0 && v[i + 11] != 1)
        return found(Kind::unproject_columns, 4, d);
    }
    if (const double d = same(v[i], v[i + 1], v[i + 2]); d >= 0) return found(Kind::point, 1, d);
    if (left >= 8 && size(v + i + 4) > 0 && size(v + i + 4) < size(v + i))
      if (const double d = same(double(v[i]) + v[i + 4], double(v[i + 1]) + v[i + 5], double(v[i + 2]) + v[i + 6]); d >= 0)
        return found(Kind::split, 2, d);
    if (const double d = same(-v[i], -v[i + 1], -v[i + 2]); d >= 0) return found(Kind::opposite, 1, d);
    return false;
  }
};
// Turning on the spot, both frames' cameras stand in the same place. A matrix still shows whose it is by its right axis; a
// position alone doesn't, and neither do planes: those are taken for this frame's.
bool turned_as_before(const float* v, const Field& f, const Main& camera) {
  Vec axis{};
  if ((f.kind == Kind::rows && f.vectors >= 3) || f.kind == Kind::unproject_columns)
    axis = {v[0], v[1], v[2]};
  else if (f.kind == Kind::columns || f.kind == Kind::place || f.kind == Kind::unproject)
    axis = {v[0], v[4], v[8]};
  const double size = std::sqrt(shapes::dot(axis, axis));
  if (!(size > 0)) return false;
  for (double& x : axis) x /= size;
  const double before = apart(axis, camera.right_before);
  return before < .01 && before < apart(axis, camera.right);
}
}  // namespace

double slack(const Vec& eye) { return 1e-3 + 1e-6 * reach(eye); }
double apart(const Vec& a, const Vec& b) {
  return std::max({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])});
}

View read(const float* v, size_t count, Main& out) {
  if (count * 4 < layout.least) return View::none;
  const shapes::Matrix now{v + layout.now / 4, true}, before{v + layout.before / 4, true},
      main{v + layout.main / 4, true}, own{v + layout.own / 4, true};
  if (!shapes::rigid(now.m, true) || !shapes::rigid(before.m, true) || !shapes::perspective(main.m, true))
    return View::none;
  // Every view's block carries the main view's projection beside its place in the frame before, and probably that frame's: while the game zooms, the main view's own has another lens.
  // So the lenses can't be compared. The main view is the one with that projection's shape and its way to write depth. Where that is reversed, the number is near / (far - near): almost
  // 0 in the world, more for a map seen from kilometres above, so only the direction counts. Where it isn't, the number itself does, which keeps out shadow maps with far / near below
  // about 100; beyond that only their shape does. A shadow map has no perspective, or is square. In the captured frames this rule and the one that compares the lenses agree on all 2,707 blocks with a camera (tools/probe/anvil12_camera_test.cpp).
  if (!shapes::perspective(own.m, true)) return View::other;
  const double shape = own(1, 1) * main(0, 0), shape_of_main = main(1, 1) * own(0, 0);
  if (!(std::abs(shape - shape_of_main) < 1e-3 * std::abs(shape_of_main))) return View::other;
  if (!(main(2, 2) > -.5 ? own(2, 2) > -.5 : std::abs(own(2, 2) - main(2, 2)) < .01)) return out.deep = own(2, 2), out.near_by = own(3, 2), out.other_depth = true, View::other;
  for (int i = 0; i < 3; ++i) {
    out.right[i] = now(0, i), out.eye[i] = now(3, i);
    out.right_before[i] = before(0, i), out.eye_before[i] = before(3, i);
  }
  out.across = own(0, 0), out.tall = own(1, 1), out.deep = own(2, 2), out.near_by = own(3, 2), out.across_before = main(0, 0);
  out.known = true;
  return View::main;
}

namespace {
// next(i): where to look after float `i`, if nothing was found there.
template <class Next>
std::vector<Field> look(const float* block, size_t count, const Main& camera, size_t first, Next next) {
  std::vector<Field> fields;
  // Near the world's origin a position can't be told from ordinary small numbers.
  if (!camera.known || reach(camera.eye) < 10) return fields;
  const Test now{block, camera.eye}, before{block, camera.eye_before};
  const bool on_the_spot = apart(camera.eye, camera.eye_before) < slack(camera.eye) &&
                           apart(camera.right, camera.right_before) > same_axis;
  for (size_t i = first; i + 4 <= count;) {
    Field f{}, g{};
    double off{}, off_before{};
    const bool a = now.at(i, count - i, f, off), b = before.at(i, count - i, g, off_before);
    if (!a && !b) {
      i = next(i + 4);
      continue;
    }
    if (!a || (b && (g.vectors > f.vectors || (g.vectors == f.vectors && off_before < off)))) f = g, f.before = true;
    if (on_the_spot && a && b) f.before = turned_as_before(block + i, f, camera);
    fields.push_back(f);
    i = next(i + f.vectors * 4);
  }
  return fields;
}
}  // namespace
std::vector<Field> find(const float* block, size_t count, const Main& camera) {
  return look(block, count, camera, 0, [](size_t i) { return i; });
}
std::vector<Field> find(const float* block, size_t count, const Main& camera, const std::vector<uint32_t>& starts) {
  auto at = starts.begin();
  const auto next = [&](size_t i) {
    while (at != starts.end() && *at * size_t(4) < i) ++at;
    return at == starts.end() ? count : *at * size_t(4);
  };
  return look(block, count, camera, next(0), next);
}

Clip clip_at(const float* m, const Main& camera) {
  if (!camera.known || !shapes::finite(m, 16)) return Clip::no;
  const auto size = [](const float* r) { return std::abs(double(r[0])) + std::abs(double(r[1])) + std::abs(double(r[2])); };
  if (!(size(m) > 0) || !(size(m + 4) > 0) || !(size(m + 12) > 0)) return Clip::no;
  // Depth and w both come from the same view z, whatever object is in the matrix: this sum leaves the projection's constant.
  const auto sum = [&](int i) { return m[8 + i] + camera.deep * m[12 + i]; };
  const double close = 1e-6 * std::max(1., size(m + 12)) + 1e-6 * std::abs(camera.near_by);
  const bool alike = std::abs(sum(0)) < close && std::abs(sum(1)) < close && std::abs(sum(2)) < close &&
                     std::abs(sum(3) - camera.near_by) < 1e-2 * std::abs(camera.near_by) + 1e-6 * std::abs(m[15]);
  return alike ? Clip::yes : Clip::other_depth;
}

bool relative_at(const float* row) {
  return std::all_of(row, row + 4, [](float x) { return plausible(x, x, 0); });
}

bool place_at(const float* row) {
  return row[3] != 0 && std::all_of(row, row + 3, [](float x) { return plausible(x, x, 0); });
}

void move(float* block, const std::vector<Field>& fields, const Main& camera, double distance) {
  for (const auto& f : fields) {
    const Vec& right = f.before ? camera.right_before : camera.right;
    const double d[3] = {right[0] * distance, right[1] * distance, right[2] * distance};
    float* v = block + f.at;
    auto add = [](float& x, double by) { x = float(x + by); };
    switch (f.kind) {
      case Kind::rows:
        for (int r = 0; r < f.vectors; ++r)
          add(v[r * 4 + 3], -(v[r * 4] * d[0] + v[r * 4 + 1] * d[1] + v[r * 4 + 2] * d[2]));
        break;
      case Kind::columns:
        for (int c = 0; c < 4; ++c) add(v[12 + c], -(v[c] * d[0] + v[4 + c] * d[1] + v[8 + c] * d[2]));
        break;
      case Kind::place:
        for (int r = 0; r < 3; ++r) add(v[r * 4 + 3], d[r]);
        break;
      case Kind::point:
      case Kind::split:
      case Kind::opposite:
        for (int i = 0; i < 3; ++i) add(v[i], f.kind == Kind::opposite ? -d[i] : d[i]);
        break;
      case Kind::unproject:
        for (int r = 0; r < 3; ++r)
          for (int c = 0; c < 4; ++c) add(v[r * 4 + c], d[r] * v[12 + c]);
        break;
      case Kind::unproject_columns:
        for (int c = 0; c < 4; ++c)
          for (int r = 0; r < 3; ++r) add(v[c * 4 + r], d[r] * v[c * 4 + 3]);
        break;
      case Kind::clip:  // in the view everything goes `distance` to the left, and only clip x depends on that
        add(v[3], -(f.before ? camera.across_before : camera.across) * distance);
        break;
      case Kind::relative:  // the moved camera's places are that much shorter, and the result has to be the same
        for (int r = 0; r < f.vectors; ++r) add(v[r * 4 + 3], v[r * 4] * d[0] + v[r * 4 + 1] * d[1] + v[r * 4 + 2] * d[2]);
        break;
      case Kind::places:
        for (int r = 0; r < f.vectors; ++r)
          for (int i = 0; i < 3; ++i) add(v[r * 4 + i], -d[i]);
        break;
    }
  }
}

std::string describe(const std::vector<Field>& fields) {
  static const char* const names[] = {"rows", "columns", "place", "point", "opposite", "split", "unproject", "unproject-t", "clip", "relative", "places"};
  std::string text;
  for (const auto& f : fields)
    text += (text.empty() ? "" : " ") + std::string(names[int(f.kind)]) + (f.before ? "'" : "") + "@" + std::to_string(f.at * 4);
  return text;
}
}  // namespace anvil12::camera
