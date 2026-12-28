// Every golden case of the VTK readers and the choice of reader.
#include "simres/_vtk_golden.h"

// The one case the C reader answers differently on purpose: XML nested 1000 deep, past the reader's 256 levels.
TEST(vtk_xml) { CHECK(vtk_golden_group("vtk_xml", "nested_1000_deep") >= 340); }
TEST(vtk_legacy) { CHECK(vtk_golden_group("vtk_legacy", nullptr) >= 95); }
TEST(pvd) { CHECK(vtk_golden_group("pvd", nullptr) >= 22); }
TEST(series) { CHECK(vtk_golden_group("series", nullptr) >= 17); }
TEST(dispatch) { CHECK(vtk_golden_group("dispatch", nullptr) >= 9); }

TEST_MAIN
