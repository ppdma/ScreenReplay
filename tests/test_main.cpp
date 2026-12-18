#include "test_framework.h"

#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int ran = 0;
    for (const auto& t : srtest::Registry()) {
        if (filter && t.name.find(filter) == std::string::npos) continue;
        std::printf("[ RUN  ] %s\n", t.name.c_str());
        const int before = srtest::Failures();
        try {
            t.fn();
        } catch (const std::exception& e) {
            srtest::ReportFailure(__FILE__, __LINE__, std::string("exception: ") + e.what());
        } catch (...) {
            srtest::ReportFailure(__FILE__, __LINE__, "unknown exception");
        }
        ++ran;
        std::printf("[ %s ] %s\n", srtest::Failures() == before ? " OK " : "FAIL", t.name.c_str());
    }
    std::printf("\n%d test(s) run, %d check(s) failed\n", ran, srtest::Failures());
    return srtest::Failures() == 0 && ran > 0 ? 0 : 1;
}
