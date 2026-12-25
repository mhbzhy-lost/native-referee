#include "__PREFIX__/__PREFIX___c_api.h"
#include "mde_check.h"

int main(int argc, char** argv) {
  (void)argc;
  (void)argv;
  MDE_SET_VECTOR_FILE("spec/vectors/chassis_smoke_vectors.json");

  // Vector 1: abi_version_positive
  MDE_CHECK(__PREFIX___abi_version() > 0);
  MDE_RECORD_VECTOR();

  // Vector 2: abi_version_matches_macro
  MDE_CHECK(__PREFIX___abi_version() == __PREFIX_UPPER___ABI_VERSION);
  MDE_RECORD_VECTOR();

  MDE_PRINT_STATS();
  return MDE_TEST_EXIT_CODE();
}
