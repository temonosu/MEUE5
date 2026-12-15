// Compiles the real geo.box generator (src/nodes/geo) into this test binary: test_geomod links only the
// geomod and base node modules, and the topology tests must run on the generators users actually have
// (geo.box gives every face its own points, unlike the welded test.box). The node registers itself.
#include "nodes/geo/geo_box.cpp" // NOLINT(bugprone-suspicious-include)
