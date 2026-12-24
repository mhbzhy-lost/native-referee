#include "__PREFIX__/__PREFIX___c_api.h"
#include "mde_check.h"

int main(void) {
  MDE_CHECK(__PREFIX___abi_version() == __PREFIX_UPPER___ABI_VERSION);
  MDE_PRINT_STATS();
  return MDE_TEST_EXIT_CODE();
}
