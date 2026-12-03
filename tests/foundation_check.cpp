#include "worker.h"
#include "counters.h"
#include "update.h"
#include "perf_key.h"
#include <pdh.h>
#include <iostream>
#include <stdexcept>

namespace {
void require(bool condition, const char* name) {
    if (!condition) throw std::runtime_error(name);
    std::cout << "PASS " << name << '\n';
}
}
int wmain(int argc, wchar_t**) {
    try {
        auto delivery = std::make_shared<mech::Delivery>();
        delivery->post({mech::ResultKind::sample, 1, L"first"});
        delivery->post({mech::ResultKind::command, 7, L"command"});
        delivery->post({mech::ResultKind::sample, 2, L"latest"});
        auto pending = delivery->take();
        require(pending.size() == 2 && pending[0].sequence == 2 && pending[1].sequence == 7,
                "slow UI receives coalesced latest sample and every command");
        delivery->close();
        delivery->post({mech::ResultKind::ble, 0, L"late callback"});
        require(delivery->take().empty(), "closed delivery rejects late callback");
        using mech::update::parse, mech::update::Version;
        require(parse("v3.1.0") == Version{3, 1, 0} && parse("3.1") == Version{3, 1, 0} &&
                    parse("v10.0.2") == Version{10, 0, 2},
                "release tags are versions");
        require(!parse("v3") && !parse("v3.1.0-beta") && !parse("3.1.0.1") && !parse("v-1.0") && !parse("v3..1") &&
                    !parse(""),
                "other tags are not versions");
        require(*parse("v10.0.0") > *parse("v9.9.9") && *parse("v3.0.1") > *parse("v3.0.0") &&
                    !(*parse("v3.0.0") > *parse("3.0")),
                "versions compare by number");
        require(mech::update::latestTag(R"({"tag_name":"v3.1.0","name":"MechControl v3.1.0"})") == "v3.1.0",
                "the latest release's tag is read from GitHub's reply");
        bool refused = false;
        try {
            mech::update::latestTag(R"({"message":"Not Found"})");
        } catch (const std::runtime_error&) {
            refused = true;
        }
        require(refused && mech::update::current()[0] >= 3,
                "a reply without a tag is an error; this build has a version");
        using mech::perf_key::next;
        std::array<bool, 5> all{true, true, true, true, true}, gap{true, true, true, false, true}, none{true, true};
        require(next(3, all) == 4 && next(4, all) == 5 && next(5, all) == 3, "the performance key cycles slots 3-5");
        require(next(0, all) == 3 && next(1, all) == 3 && next(3, gap) == 5 && next(5, gap) == 3 &&
                    next(4, gap) == 5,
                "the performance key starts at slot 3 and skips empty slots");
        require(next(3, none) == 0 && next(0, none) == 0, "the performance key loads nothing without saved slots");
        if (argc > 1) {
            mech::Counters counters;
            require(counters.error() == ERROR_SUCCESS, "native PerfLib provider starts");
            counters.publish(1234, 2345);
            PDH_HQUERY query = nullptr;
            require(PdhOpenQueryW(nullptr, 0, &query) == ERROR_SUCCESS, "PDH query opens");
            struct Query {
                PDH_HQUERY value;
                ~Query() { PdhCloseQuery(value); }
            } cleanup{query};
            PDH_HCOUNTER cpu, gpu;
            require(PdhAddEnglishCounterW(query, L"\\MechControl\\CPU Fan RPM", 0, &cpu) == ERROR_SUCCESS,
                    "CPU counter exact path");
            require(PdhAddEnglishCounterW(query, L"\\MechControl\\GPU Fan RPM", 0, &gpu) == ERROR_SUCCESS,
                    "GPU counter exact path");
            require(PdhCollectQueryData(query) == ERROR_SUCCESS, "PDH collects native counters");
            for (auto [counter, expected] : {std::pair{cpu, 1234LL}, std::pair{gpu, 2345LL}}) {
                PDH_FMT_COUNTERVALUE value{};
                require(PdhGetFormattedCounterValue(counter, PDH_FMT_LARGE, nullptr, &value) == ERROR_SUCCESS &&
                            value.CStatus == ERROR_SUCCESS && value.largeValue == expected,
                        "PDH reads published 64-bit raw RPM");
            }
            counters.publish(3456, 4567);
            require(PdhCollectQueryData(query) == ERROR_SUCCESS, "PDH collects update");
            PDH_FMT_COUNTERVALUE value{};
            require(PdhGetFormattedCounterValue(cpu, PDH_FMT_LARGE, nullptr, &value) == ERROR_SUCCESS &&
                        value.largeValue == 3456,
                    "PDH observes subsequent publication");
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
