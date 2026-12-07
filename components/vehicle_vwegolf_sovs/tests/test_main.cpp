#include "test_util.hpp"

int tests_run = 0;
int tests_passed = 0;
OvmsEvents MyEvents;

void run_command_tests();
void run_climate_run_tests();

int main() {
    printf("=== SOVS layer tests ===\n");
    run_command_tests();
    run_climate_run_tests();
    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
