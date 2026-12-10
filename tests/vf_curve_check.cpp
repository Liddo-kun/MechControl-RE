// V/F curve checks on synthetic equations and a fake driver. The comparison with Jon's Python tool and the round trip
// on the real GPU are local tools beside the evidence (re/evidence/vf-curve).
#include "vf_fixture.h"
#include <iostream>

using namespace mech;
using namespace mech::nv;
using namespace mech::nv::vf;
using namespace vf_fixture;
namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
    std::cout << "PASS " << message << '\n';
}
template <class F> std::string refusal(F f) {
    try {
        f();
    } catch (const std::exception& e) {
        return e.what();
    }
    return "";
}
std::filesystem::path fresh(const std::filesystem::path& root, const char* name) {
    auto p = root / name;
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p;
}
void fixtures(const std::filesystem::path& root) {
    Synthetic s;
    Model m(s.info_trimmed(), s.records_trimmed(), s.variable_info, s.variable_records);
    {
        auto at = [&](const Equations& E, double mv, double celsius) { return Env(m, E, mv * 1000, celsius).equ(0); };
        double slow = 200 + double(0.0018f) * 650000;
        check(at(m.E, 650, 59) == slow && at(m.E, 600, 59) == 200 + double(0.0018f) * 600000,
              "below the switch voltage the stock curve is the slow curve");
        check(at(m.E, 750, 20) == 300 + double(0.002f) * 750000 - 20, "a line's fixed correction is added");
        check(at(m.E, 950, 29.5) == 750 + double(0.0015f) * 950000 - 0.5 * 29.5 - 40 &&
                  at(m.E, 950, 30) == 750 + double(0.0015f) * 950000 - 15,
              "the cold correction applies below 30 C only");
        auto side = [&](int s, double mv) { return Env(m, m.E, mv * 1000, 59, nullptr, s).equ(0); };
        check(side(1, 500) == 180 && side(1, 650) == -18000 + double(0.03f) * 650000 &&
                  side(-1, 950) == 200 + double(0.0018f) * 950000 && side(0, 950) == at(m.E, 950, 59),
              "either side of the switch is evaluated alone at any voltage: the fast curve down to the floor, the slow "
              "curve above the switch voltage");
    }
    check(to_step(2752.0, 7.5) == 2752.5 && to_step(2751.9, 7.5) == 2745 && snap(2167, 7.5) == 2167.5,
          "the driver's rounding: whole MHz, then the highest step whose whole MHz is not above it");
    {
        auto w = with_offsets({2422.5, 2415, 2422.5, 2437.5, 2400}, {7.5, 7.5, -7.5, 15, 0}, 7.5);
        check(w == std::vector<double>({2422.5, 2422.5, 2422.5, 2452.5, 2452.5}),
              "the offset rule: +7.5 adds nothing at an x.5 clock, multiples of 15 add exactly, the curve never falls");
        check(with_offsets({2400}, {0.5}, 7.5)[0] == 2407.5 && with_offsets({2400}, {-38}, 7.5)[0] == 2362.5,
              "an offset counts as a multiple of 15 MHz, plus 7 MHz when anything was cut");
    }

    Driver d;
    Api api([&](auto id, auto& b) { d.call(id, b); });
    api.identity.device = 0x2c58;
    api.identity.bios = "98.03.5e.00.1e";
    api.identity.driver = "621.24";
    auto store = fresh(root, "store");
    auto t = vf::open(api, store);
    auto info = equation_info(api);
    auto g = gpu(api.identity, info);
    check(load_stock(store, g, info) == s.records_trimmed() &&
              meta_from_json(config::read_json(stock_path(store, g).replace_extension(".json"))).uv == t.meta.uv,
          "the tuner's first use records the live records as stock and keeps the clock curve it found");
    check(t.meta.root == 0 && t.meta.uv[0] == 498750 && t.meta.uv[1] == 506250 && t.meta.step == 15 &&
              t.meta.equal == 96 && t.refusal.empty(),
          "the clock equation, point grid and 15 MHz step are found from the driver's curve");
    auto ids = [&] {
        std::vector<std::string> v;
        for (auto& sec : t.sections) v.push_back(sec.id);
        return v;
    };
    check(
        ids() == std::vector<std::string>({"foot", "slow-main", "low", "high"}) &&
            t.sections[0].heads == std::vector{4} && t.sections[1].heads == std::vector{3} &&
            t.sections[2].heads == std::vector({6, 8}) && t.sections[3].heads == std::vector{7},
        "the steep line is the foot, each line that sets the fast or the slow curve a card, and a second line joins "
        "the line below it");
    check(t.sections[2].note.find("8 is a second line 60-70 MHz above it") != std::string::npos &&
              t.sections[2].lo == 656.25 && t.sections[2].hi == 896.25 && t.sections[3].lo == 903.75 &&
              t.sections[1].lo == 498.75 && t.sections[1].hi == 1211.25 &&
              t.sections[1].name == "Slow curve, main line" && t.sections[2].name == "Fast curve, low" &&
              t.sections[2].note.find("6 sets the clock at 656.25-896.25 mV of the fast curve") != std::string::npos,
          "a card's range is where its line is evaluated and a line outside the foot sets the clock, on its own curve");
    check(t.rules.size() == 2 && t.rules[0].id == "ch3" && t.rules[0].equs == std::vector({10, 12}) &&
              t.rules[1].id == "cold" && t.rules[1].equs == std::vector{15} &&
              t.rules[1].text.find("When the temperature is below 30 °C, the curve is lowered by ") == 0,
          "the channel 3 and cold corrections are found and described");
    check(t.slow_curve && t.second == 17 && t.switch_text.find("(700 mV on this GPU") != std::string::npos &&
              t.main_channel == 4 && t.slots.at(6).v == 3 && t.slots.at(6).v2 == 4 && t.slots.at(6).t == 6 &&
              t.slots.at(6).vt == 9 && t.slots.at(3).v == 1,
          "the switch voltage and the second curve's equation are found, and the slider terms from each formula's "
          "inputs");

    Tune tune;
    tune.global = 30;
    tune.cards["low"] = {-20, -20};
    tune.rules["cold"] = true;
    tune.ceiling = 2900;
    tune.po = 15;
    tune.pp[10] = 7.5;
    tune.mem = 500;
    auto curve = t.compile(tune, g);
    auto k0 = [&](int i) {
        float f;
        std::memcpy(&f, curve.records.at(i).data() + 76, 4);
        return f;
    };
    float hi, hi17, lo15, slow0;
    std::memcpy(&hi, curve.records.at(0).data() + 8, 4);
    std::memcpy(&hi17, curve.records.at(17).data() + 8, 4);
    std::memcpy(&lo15, curve.records.at(15).data() + 4, 4);
    std::memcpy(&slow0, curve.records.at(3).data() + 44, 4);
    std::vector<int> changed;
    for (auto& [i, r] : curve.records) changed.push_back(i);
    check(
        changed == std::vector({0, 3, 4, 6, 7, 8, 15, 17}) && k0(6) == 310 && k0(8) == 375 && k0(7) == 780 &&
            k0(4) == -17970 && slow0 == 230 && hi == 2900 && hi17 == 2900 && lo15 == 0 &&
            curve.offsets_khz[10] == 22500 && curve.offsets_khz[11] == 15000 && curve.memory_khz == 500000,
        "a tune compiles to the changed records (sliders on the fast and the slow curve's lines, a typed limit on both "
        "curves, a removed correction), offsets and the memory offset; the switch stays as it is");
    auto saved = t.state(tune);
    check(t.tune(saved).cards.at("low").l == -20 && saved["mem"] == 500 && t.compile(t.tune(saved), g) == curve &&
              curve_from_json(config::parse(to_json(curve).dump())) == curve,
          "a tune and a compiled curve survive their JSON");
    auto changed_to = [&](const char* key, config::Json value) {
        auto j = saved;
        j[key] = std::move(value);
        return refusal([&] { t.tune(j); });
    };
    check(!changed_to("ver", 1).empty() && !changed_to("ranges", {{"low", {650, 900}}}).empty() &&
              !changed_to("manual", {{"6.k0", 1}}).empty() && !changed_to("mdelta", {{"6.k0", 1}}).empty() &&
              changed_to("preview", {{"ch3", true}}).empty(),
          "a tune of another version, other cards or typed table numbers is refused");
    // A profile slot as the tab's first version (8edcb5f) saved it: with what the chart showed, an empty preview and
    // an empty mdelta.
    auto first = config::parse(
        R"({"global":30.0,"lines":true,"manual":{},"mdelta":{},"po":0.0,"pp":{"44":15.0},"preview":{},"ranges":{"foot":[498.75,648.75],"high":[903.75,1211.25],"low":[656.25,896.25]},"rules":{},"sec":{"foot":{"bend":0.0,"l":0.0,"r":0.0,"tbend":0.0,"tl":0.0,"tr":0.0},"high":{"bend":0.0,"l":0.0,"r":0.0,"tbend":0.0,"tl":0.0,"tr":0.0},"low":{"bend":0.0,"l":0.0,"r":0.0,"tbend":0.0,"tl":0.0,"tr":0.0}},"showBand":{"60":true},"showNew":{"60":true,"70":true},"showStock":{"60":true},"ver":2,"ymode":"abs"})");
    check(refusal([&] { t.tune(first); }).empty() && t.tune(first).global == 30 && t.tune(first).pp.at(44) == 15,
          "a tune stored in a profile slot by the tab's first version still loads");
    auto before_memory = saved;
    before_memory.erase("mem");
    check(refusal([&] { t.tune(before_memory); }).empty() && t.tune(before_memory).mem == 0,
          "a tune saved before Memory OC loads with the memory offset 0");

    auto applied = apply(api, curve, store);
    check(applied.equations == 8 && applied.offsets == 96 && applied.memory && d.sets.size() == 8 && d.offset_sets == 1,
          "apply writes each changed equation alone, then the graphics and memory offsets in one call");
    bool same = true;
    for (int i = 0; i < s.equations; ++i) {
        auto it = curve.records.find(i);
        same = same &&
               std::ranges::equal(record(d.live, i), it != curve.records.end() ? std::span<const uint8_t>(it->second)
                                                                               : record(s.records, i));
    }
    check(same && d.offsets[10] == 22500 && d.offsets[96] == 0 && d.offsets[97] == 0 && d.offsets[98] == 0 &&
              d.offsets[99] == 500000 && d.offsets[100] == 500000,
          "the driver then has the curve, and the memory offset on its programmable memory points only");
    check(current(api, store) == curve, "the curve on the GPU reads back as the one applied");
    auto read = points(api);
    check(read.memory.size() == 5 && read.memory_min_khz == -1000000 && read.memory_max_khz == 3000000 &&
              read.memory[4].offset_khz == 500000 && !read.memory[2].programmable && read.memory[3].programmable,
          "the memory points, their limits and offsets are read from the driver");
    auto now = t.live(records(api, info));
    check(now.E == t.equations(tune) && now.changed == changed && now.undescribed.empty(),
          "the equations read back from the driver are the tune's");
    check(apply(api, curve, store).equations == 0 && d.sets.size() == 8 && d.offset_sets == 1,
          "applying the same curve again writes nothing");
    d.follow = true;
    auto calc = t.calc(t.equations(tune), 59), slow = t.calc(t.equations(tune), 59, -1);
    check(t.fit(now.E, points(api)).equal == 96 && calc.win[0] == 3 && calc.win[40] == 6 &&
              calc.lines.at(8)[40].has_value() && !calc.lines.at(7)[40].has_value() && slow.win[40] == 3 &&
              slow.clock[40] < calc.clock[40] && slow.clock[0] == calc.clock[0] && slow.clock[95] == 2400,
          "the readback equals the calculation, the chart's calculation says what sets each point, and the slow curve "
          "is calculated at every voltage");
    auto restored = restore(api, store);
    check(restored.equations == 8 && restored.offsets == 96 && restored.memory &&
              std::ranges::equal(d.live, s.records) && d.offsets[10] == 0 && d.offsets[99] == 0 &&
              d.offsets[100] == 0 && d.offset_sets == 3,
          "restore writes the stock records and zero offsets, memory included; the offsets that go down have a write "
          "of their own, before the equations");

    auto other = curve;
    other.gpu.driver = "625.10";
    d.sets.clear();
    auto why = refusal([&] { apply(api, other, store); });
    check(why.find("driver 625.10, but the driver is now 621.24") != std::string::npos && d.sets.empty(),
          "a curve made for another driver is refused before any write");
    other = curve;
    other.gpu.equations ^= 1;
    check(!refusal([&] { apply(api, other, store); }).empty() && d.sets.empty(),
          "a curve made for another equation list is refused");
    check(refusal([&] { apply(api, curve, fresh(root, "empty")); }).find("not recorded") != std::string::npos &&
              d.sets.empty(),
          "a curve is refused where the GPU's stock records were never recorded");
    other = curve;
    other.offsets_khz[3] = 2000000;
    check(!refusal([&] { apply(api, other, store); }).empty() && d.sets.empty() && d.offset_sets == 3,
          "an offset outside the driver's limits is refused before the equations are written");
    d.refuse_records = true;
    check(refusal([&] { apply(api, curve, store); }).find("621.24") != std::string::npos && d.sets.empty(),
          "a driver that refuses the packets is reported, and nothing is written");
    d.refuse_records = false;

    auto offset_sets = d.offset_sets;
    other = curve;
    other.memory_khz = 3001000;
    auto high = refusal([&] { apply(api, other, store); });
    other.memory_khz = -1001000;
    check(high.find("memory offset") != std::string::npos && !refusal([&] { apply(api, other, store); }).empty() &&
              d.sets.empty() && d.offset_sets == offset_sets,
          "a memory offset outside the driver's limits is refused before any write");
    d.offsets[99] = d.offsets[100] = 250000;
    other = curve;
    other.memory_khz.reset();
    auto kept = apply(api, other, store);
    check(!kept.memory && kept.offsets == 96 && d.offsets[10] == 22500 && d.offsets[99] == 250000 &&
              d.offsets[100] == 250000,
          "a curve without a memory offset leaves the GPU's memory offset as it is");
    auto null_memory = to_json(curve);
    null_memory["memoryOffsetKhz"] = nullptr;
    check(!to_json(other).contains("memoryOffsetKhz") &&
              curve_from_json(config::parse(to_json(other).dump())) == other &&
              !curve_from_json(null_memory).memory_khz,
          "a curve without a memory offset survives its JSON, and a null memory offset reads as none");
    d.memory = false;
    d.sets.clear();
    offset_sets = d.offset_sets;
    auto none = refusal([&] { apply(api, curve, store); });
    other.memory_khz = 0;
    check(points(api).memory.empty() && none.find("no programmable memory") != std::string::npos && d.sets.empty() &&
              d.offset_sets == offset_sets && refusal([&] { apply(api, other, store); }).empty(),
          "without a programmable memory clock a memory offset is refused before any write, and 0 is not");
    d.memory = true;

    // A GPU whose curve the calculation equals at under 90% of its points takes only offsets.
    auto low = t.meta;
    low.equal = 80;
    Tuner refused(t.m, low);
    Tune offsets_only;
    offsets_only.po = 15;
    offsets_only.pp[10] = 7.5;
    offsets_only.mem = 500;
    auto only = refused.compile(offsets_only, g);
    check(!refused.refusal.empty() && only.records.empty() && only.offsets_khz == curve.offsets_khz &&
              only.memory_khz == 500000 && !refusal([&] { refused.compile(tune, g); }).empty() &&
              refused.tune(refused.state(offsets_only)).pp == offsets_only.pp,
          "where the calculation does not match the driver's curve, offsets compile without equation records, a tune "
          "that changes equations is refused, and an offsets-only tune survives its JSON");
    restore(api, store);
    d.sets.clear();
    auto wrote = apply(api, only, store);
    check(wrote.equations == 0 && wrote.offsets == 96 && wrote.memory && d.sets.empty() &&
              std::ranges::equal(d.live, s.records) && d.offsets[10] == 22500 && d.offsets[99] == 500000 &&
              current(api, store) == only,
          "an offsets-only curve writes only the offsets and reads back as applied");

    auto bad = s;
    put(bad.info, 1092 + 9 * 76, 7);
    check(refusal([&] {
              Model(bad.info_trimmed(), bad.records_trimmed(), bad.variable_info, bad.variable_records);
          }).find("type MechControl does not know") != std::string::npos,
          "an unknown equation type is refused");
    auto gaps = s;
    gaps.info[4] &= ~uint8_t(2);
    check(!refusal([&] { equation_count(gaps.info); }).empty(), "an equation list with gaps is refused");
    config::write_text(stock_path(store, g), "short", false);
    check(!refusal([&] { load_stock(store, g, info); }).empty(), "a damaged stock file is refused");
}
}
int main() {
    try {
        auto root = std::filesystem::path(L"C:/Temp/tandem/mechcontrol-check/vf-curve") /
                    std::to_wstring(GetCurrentProcessId());
        std::filesystem::create_directories(root);
        fixtures(root);
        std::filesystem::remove_all(root);
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "FAIL " << ex.what() << '\n';
        return 1;
    }
}
