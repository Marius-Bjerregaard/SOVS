#include "test_util.hpp"

int tests_run = 0;
int tests_passed = 0;
std::vector<std::string> g_events;

void run_command_tests();
void run_climate_run_tests();
void test_extras();
void test_auto();
void test_frost();

int main() {
    printf("=== SOVS layer tests ===\n");
    run_command_tests();
    run_climate_run_tests();
    test_extras();
    test_auto();
    test_frost();
    printf("\n%d/%d tests passed\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
