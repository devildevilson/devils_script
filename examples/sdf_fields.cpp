// Signed distance fields written as scripts: a capsule, a yawed box and a tilted rubble stone.
//
// The three scripts come from a terrain generator (devils_engine, GN09 playground), where every shape
// is a small script evaluated at a sample point. Cuts (the capsule and the box) return the signed
// distance to the shape, negative inside the hollow they carve; fills (the rubble stone) return the
// rock field, positive inside the rock. The generator evaluates them over large grids of points,
// which is what process_batch(independent) is for.
//
// The point and the shape parameters are one record. Each field is registered as a function of the
// scope `shape_ref` through one getter template, so a script names them bare: `x`, `radius`, `half_x`.
// The getters only read the record, so they are registered for batching: together with the builtin
// math and the `ctx_save` locals, each shape compiles to one column region. Intermediate values go to
// saved slots with `ctx_save` and come back as `ctx:saved:name`.
#include "devils_script/system.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

namespace ds = devils_script;

struct shape_input {
  double x, y, z;                          // the sample point
  double a_x, a_y, a_z, b_x, b_y, b_z;     // capsule axis
  double radius;
  double centre_x, centre_y, centre_z;     // box and rubble
  double half_x, half_y, half_z;
  double yaw_c, yaw_s;                     // box yaw as cos/sin
  double phase, tilt_x, tilt_y, angular;   // rubble orientation and roundness
  double terrain_detail;                   // a noise sample in the generator; a constant here
};

struct shape_ref {
  const shape_input* in;
  bool valid() const { return in != nullptr; }
};

template <double shape_input::*field>
double get(shape_ref s) { return s.in->*field; }

constexpr const char* capsule = R"ds({
 ctx_save = { dx = b_x-a_x, dy = b_y-a_y, dz = b_z-a_z, px = x-a_x, py = y-a_y, pz = z-a_z }
 ctx_save = { t = clamp((ctx:saved:px*ctx:saved:dx+ctx:saved:py*ctx:saved:dy+ctx:saved:pz*ctx:saved:dz)/max(ctx:saved:dx*ctx:saved:dx+ctx:saved:dy*ctx:saved:dy+ctx:saved:dz*ctx:saved:dz,1e-12),0,1) }
 ctx_save = { qx = ctx:saved:px-ctx:saved:t*ctx:saved:dx, qy = ctx:saved:py-ctx:saved:t*ctx:saved:dy, qz = ctx:saved:pz-ctx:saved:t*ctx:saved:dz }
 sqrt(ctx:saved:qx*ctx:saved:qx+ctx:saved:qy*ctx:saved:qy+ctx:saved:qz*ctx:saved:qz)-radius
})ds";

constexpr const char* box = R"ds({
 ctx_save = { dx = x-centre_x, dz = z-centre_z }
 ctx_save = { qx = abs(ctx:saved:dx*yaw_c+ctx:saved:dz*yaw_s)-half_x, qy = abs(y-centre_y)-half_y, qz = abs(ctx:saved:dz*yaw_c-ctx:saved:dx*yaw_s)-half_z }
 sqrt(max(ctx:saved:qx,0)*max(ctx:saved:qx,0)+max(ctx:saved:qy,0)*max(ctx:saved:qy,0)+max(ctx:saved:qz,0)*max(ctx:saved:qz,0))+min(max(ctx:saved:qx,max(ctx:saved:qy,ctx:saved:qz)),0)
})ds";

// A fill: positive inside. Rotated by yaw `phase`, then tilted; `angular` blends a round stone (0)
// into a squarer one (1).
constexpr const char* rubble = R"ds({
 ctx_save = { dx = x-centre_x, dy = y-centre_y, dz = z-centre_z }
 ctx_save = { rx = ctx:saved:dx*cos(phase)+ctx:saved:dz*sin(phase), rz = -ctx:saved:dx*sin(phase)+ctx:saved:dz*cos(phase) }
 ctx_save = { py = ctx:saved:dy*cos(tilt_x)+ctx:saved:rz*sin(tilt_x), pz = -ctx:saved:dy*sin(tilt_x)+ctx:saved:rz*cos(tilt_x) }
 ctx_save = { qx = abs((ctx:saved:rx*cos(tilt_y)+ctx:saved:py*sin(tilt_y))/half_x), qy = abs((-ctx:saved:rx*sin(tilt_y)+ctx:saved:py*cos(tilt_y))/half_y), qz = abs(ctx:saved:pz/half_z) }
 ctx_save = { a = ctx:saved:qx*ctx:saved:qx, b = ctx:saved:qy*ctx:saved:qy, c = ctx:saved:qz*ctx:saved:qz }
 (1-mix(sqrt(ctx:saved:a+ctx:saved:b+ctx:saved:c),sqrt(sqrt(ctx:saved:a*ctx:saved:a+ctx:saved:b*ctx:saved:b+ctx:saved:c*ctx:saved:c)),angular))*min(half_x,min(half_y,half_z))+0.6*terrain_detail
})ds";

// The same capsule in C++, to check the script against.
double native_capsule(const shape_input& s) {
  const double dx = s.b_x - s.a_x, dy = s.b_y - s.a_y, dz = s.b_z - s.a_z;
  const double px = s.x - s.a_x, py = s.y - s.a_y, pz = s.z - s.a_z;
  const double t = std::clamp((px * dx + py * dy + pz * dz) / std::max(dx * dx + dy * dy + dz * dz, 1e-12), 0.0, 1.0);
  const double qx = px - t * dx, qy = py - t * dy, qz = pz - t * dz;
  return std::sqrt(qx * qx + qy * qy + qz * qz) - s.radius;
}

int main() {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  sys.register_batch_function<&get<&shape_input::x>>("x");
  sys.register_batch_function<&get<&shape_input::y>>("y");
  sys.register_batch_function<&get<&shape_input::z>>("z");
  sys.register_batch_function<&get<&shape_input::a_x>>("a_x");
  sys.register_batch_function<&get<&shape_input::a_y>>("a_y");
  sys.register_batch_function<&get<&shape_input::a_z>>("a_z");
  sys.register_batch_function<&get<&shape_input::b_x>>("b_x");
  sys.register_batch_function<&get<&shape_input::b_y>>("b_y");
  sys.register_batch_function<&get<&shape_input::b_z>>("b_z");
  sys.register_batch_function<&get<&shape_input::radius>>("radius");
  sys.register_batch_function<&get<&shape_input::centre_x>>("centre_x");
  sys.register_batch_function<&get<&shape_input::centre_y>>("centre_y");
  sys.register_batch_function<&get<&shape_input::centre_z>>("centre_z");
  sys.register_batch_function<&get<&shape_input::half_x>>("half_x");
  sys.register_batch_function<&get<&shape_input::half_y>>("half_y");
  sys.register_batch_function<&get<&shape_input::half_z>>("half_z");
  sys.register_batch_function<&get<&shape_input::yaw_c>>("yaw_c");
  sys.register_batch_function<&get<&shape_input::yaw_s>>("yaw_s");
  sys.register_batch_function<&get<&shape_input::phase>>("phase");
  sys.register_batch_function<&get<&shape_input::tilt_x>>("tilt_x");
  sys.register_batch_function<&get<&shape_input::tilt_y>>("tilt_y");
  sys.register_batch_function<&get<&shape_input::angular>>("angular");
  sys.register_batch_function<&get<&shape_input::terrain_detail>>("terrain_detail");

  const std::array<std::pair<const char*, ds::container>, 3> shapes{{
    { "capsule", sys.parse<double, shape_ref>("capsule", capsule) },
    { "box", sys.parse<double, shape_ref>("box", box) },
    { "rubble", sys.parse<double, shape_ref>("rubble", rubble) },
  }};

  // One row of sample points through all three shapes; each point is one context of the batch.
  constexpr size_t count = std::min<size_t>(16, ds::script_container::max_independent_batch_size);
  const double yaw = 0.6;
  std::vector<shape_input> inputs(count);
  for (size_t i = 0; i < count; ++i) {
    inputs[i] = shape_input{
      -4.0 + 0.5 * double(i), 0.5, 0.25,
      -2.0, 0.0, 0.0, 2.0, 1.0, 0.0,
      1.0,
      0.0, 0.0, 0.0,
      1.5, 1.0, 0.75,
      std::cos(yaw), std::sin(yaw),
      0.4, 0.2, -0.3, 0.5,
      0.1,
    };
  }

  std::vector<ds::context> contexts(count);
  std::vector<ds::context*> rows(count);
  std::array<std::vector<double>, 3> distances;
  for (size_t s = 0; s < shapes.size(); ++s) {
    const auto& script = shapes[s].second;
    for (size_t i = 0; i < count; ++i) {
      contexts[i].clear();
      contexts[i].set_arg(0, shape_ref{ &inputs[i] });
      rows[i] = &contexts[i];
    }
    script.process_batch(rows, ds::batch_order::independent);
    for (size_t i = 0; i < count; ++i) distances[s].push_back(contexts[i].get_return<double>());
  }

  int failures = 0;
  for (size_t s = 0; s < shapes.size(); ++s) {
    const auto& script = shapes[s].second;
    size_t regions = 0;
    for (size_t pc = 0; pc < script.cmds.size(); ++pc) regions += script.has_batch_region(pc);
    std::printf("%s: %zu commands, %zu column region(s)\n", shapes[s].first, script.cmds.size(), regions);
    // The scalar VM gives the same distances.
    for (size_t i = 0; i < count; ++i) {
      ds::context scalar;
      scalar.set_arg(0, shape_ref{ &inputs[i] });
      script.process(&scalar);
      if (scalar.get_return<double>() != distances[s][i]) ++failures;
    }
  }
  std::printf("%6s %10s %10s %10s\n", "x", "capsule", "box", "rubble");
  for (size_t i = 0; i < count; ++i) {
    std::printf("%6.2f %10.4f %10.4f %10.4f\n", inputs[i].x, distances[0][i], distances[1][i], distances[2][i]);
    if (std::abs(distances[0][i] - native_capsule(inputs[i])) > 1e-12) ++failures;
  }
  if (failures != 0) std::printf("%d capsule distance(s) differ from the C++ version\n", failures);
  return failures == 0 ? 0 : 1;
}
