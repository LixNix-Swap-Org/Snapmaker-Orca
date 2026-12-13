#include <catch2/catch_all.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "libslic3r/FilamentFlowColumns.hpp"
#include "libslic3r/NozzleFilamentScaling.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "test_utils.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

// Filament values scaled to the nozzle that prints them (libslic3r/NozzleFilamentScaling.hpp).

namespace {

const char *const U1_04         = "Snapmaker U1 (0.4 nozzle)";
const char *const U1_PROCESS_04 = "0.20mm Standard @Snapmaker U1 (0.4 nozzle)";
const char *const PLA_02        = "Generic PLA @U1 0.2 nozzle";
const char *const PLA_04        = "Generic PLA @U1 0.4 nozzle";
const char *const PLA_06        = "Generic PLA @U1 0.6 nozzle";
const char *const PLA_08        = "Generic PLA @U1 0.8 nozzle";
// A PLA with a U1 profile for 0.4 mm only, and a carbon fiber one and a wood one with none for 0.2 mm.
const char *const ONLY_04       = "Polymaker General PLA Family @U1 0.4 nozzle";
const char *const PLA_CF_04     = "Snapmaker PLA-CF @U1 0.4 nozzle";
const char *const WOOD_04       = "Snapmaker PLA Wood @U1 0.4 nozzle";

std::unique_ptr<PresetBundle> load_snapmaker_bundle()
{
    auto bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(PROFILES_DIR, "Snapmaker", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          nullptr, /*allow_cache=*/false);
    return bundle;
}

Preset &filament(PresetBundle &bundle, const std::string &name)
{
    Preset *preset = bundle.filaments.find_preset(name, false, true);
    REQUIRE(preset != nullptr);
    return *preset;
}

// The U1 0.4 preset with `head_sizes`, `slots` as filament i on extruder i (automatic map), scaling on.
void select_u1(PresetBundle &bundle, const std::vector<double> &head_sizes, const std::vector<std::string> &slots)
{
    REQUIRE(bundle.printers.select_preset_by_name(U1_04, true));
    REQUIRE(bundle.prints.select_preset_by_name(U1_PROCESS_04, true));
    bundle.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter", true)->values = head_sizes;
    bundle.filament_presets = slots;
    REQUIRE(bundle.filaments.select_preset_by_name(slots.front(), true));
    bundle.project_config.option<ConfigOptionInts>("filament_map", true)->values = std::vector<int>(slots.size(), 1);
    bundle.project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = fmmAutoForFlush;
    bundle.filament_nozzle_scaling = true;
}

// A user preset made from `parent`, pinned to `printers`.
void add_user_filament(PresetBundle &bundle, const std::string &name, const std::string &parent, const std::vector<std::string> &printers)
{
    DynamicPrintConfig config = filament(bundle, parent).config;
    config.option<ConfigOptionString>("inherits", true)->value              = parent;
    config.option<ConfigOptionStrings>("compatible_printers", true)->values = printers;
    bundle.filaments.load_preset(std::string(), name, std::move(config), /*select=*/false).is_visible = true;
}

// A system preset of the filament library with the values of `source` that restricts no printer.
void add_library_filament(PresetBundle &bundle, const std::string &name, const std::string &source)
{
    static VendorProfile library = [] {
        VendorProfile v(PresetBundle::ORCA_FILAMENT_LIBRARY);
        v.name = PresetBundle::ORCA_FILAMENT_LIBRARY;
        return v;
    }();
    DynamicPrintConfig config = filament(bundle, source).config;
    config.option<ConfigOptionStrings>("compatible_printers", true)->values.clear();
    config.option<ConfigOptionString>("compatible_printers_condition", true)->value.clear();
    Preset &preset    = bundle.filaments.load_preset(std::string(), name, std::move(config), false);
    preset.is_visible = true;
    preset.is_system  = true;
    preset.vendor     = &library;
}

// The U1 machine preset of the nozzle size spelled `size` ("0.2").
const Preset &u1_machine(const PresetBundle &bundle, const std::string &size)
{
    const Preset *machine = bundle.printers.find_preset("Snapmaker U1 (" + size + " nozzle)", false);
    REQUIRE(machine != nullptr);
    return *machine;
}

// The first value of `key` for filament slot `slot` of a full config (expanded or not).
double slot_value(const DynamicPrintConfig &config, const std::string &key, size_t slot)
{
    const auto *values = dynamic_cast<const ConfigOptionVector<double> *>(config.option(key));
    REQUIRE(values != nullptr);
    size_t      index = slot;
    const auto *self  = config.option<ConfigOptionInts>("filament_self_index");
    if (filament_options_with_variant.count(key) != 0 && self != nullptr && self->values.size() == values->values.size()) {
        const auto it = std::find(self->values.begin(), self->values.end(), int(slot + 1));
        REQUIRE(it != self->values.end());
        index = size_t(it - self->values.begin());
    }
    REQUIRE(index < values->values.size());
    return values->values[index];
}

// Every column of `key` for filament slot `slot` of an unexpanded full config, in the preset's variant order.
std::vector<double> slot_columns(const DynamicPrintConfig &config, const std::string &key, size_t slot)
{
    const auto *values = dynamic_cast<const ConfigOptionVector<double> *>(config.option(key));
    const auto *self   = config.option<ConfigOptionInts>("filament_self_index");
    REQUIRE(values != nullptr);
    REQUIRE(self != nullptr);
    REQUIRE(self->values.size() == values->values.size());
    std::vector<double> out;
    for (size_t index = 0; index < values->values.size(); ++index)
        if (self->values[index] == int(slot + 1))
            out.push_back(values->values[index]);
    return out;
}

// Every column of every scaled key of `config`.
NozzleFilament::KeptColumns every_column(const DynamicPrintConfig &config)
{
    NozzleFilament::KeptColumns out;
    for (const std::string &key : NozzleFilament::scaled_keys())
        if (const auto *values = dynamic_cast<const ConfigOptionVectorBase *>(config.option(key)); values != nullptr)
            for (size_t column = 0; column < values->size(); ++column)
                out[key].insert(column);
    return out;
}

double first_value(const Preset &preset, const std::string &key)
{
    const auto *values = dynamic_cast<const ConfigOptionVector<double> *>(preset.config.option(key));
    REQUIRE(values != nullptr);
    REQUIRE(!values->values.empty());
    return values->values.front();
}

double rounded(double value, double step) { return std::round(value / step) * step; }

// The volumetric speed `value` made for `from` scaled to `to`, by the published factors.
double expected_flow(const std::string &type, double value, double from, double to)
{
    double scaled = value * NozzleFilament::flow_factor(type, false, to) / NozzleFilament::flow_factor(type, false, from);
    if (const double ceiling = NozzleFilament::flow_ceiling(type, false, to); ceiling > 0.)
        scaled = std::min(scaled, ceiling);
    if (to > from)
        scaled = std::max(scaled, value);
    return rounded(scaled, 0.01);
}

double expected_pressure_advance(const std::string &type, double value, double from, double to)
{
    return rounded(value * NozzleFilament::pressure_advance_factor(type, false, to) / NozzleFilament::pressure_advance_factor(type, false, from), 0.0001);
}

} // namespace

TEST_CASE("The scaling factors are 1 at 0.4 mm and follow the nozzle size", "[NozzleFilamentScaling]")
{
    const std::string type    = GENERATE(as<std::string>{}, "PLA", "PETG", "ABS", "PA-CF", "TPU", "PVA", "SBS");
    const bool        support = type == "PVA";
    CHECK_THAT(NozzleFilament::flow_factor(type, support, 0.4), WithinAbs(1., 1e-9));
    CHECK_THAT(NozzleFilament::pressure_advance_factor(type, support, 0.4), WithinAbs(1., 1e-9));
    CHECK_THAT(NozzleFilament::flow_ceiling(type, support, 0.4), WithinAbs(0., 1e-12));
    CHECK(NozzleFilament::flow_ceiling(type, support, 0.2) > 0.);

    // Smaller nozzles flow less and need more pressure advance; larger ones the reverse.
    const std::vector<double> sizes { 0.2, 0.25, 0.3, 0.35, 0.4, 0.5, 0.6, 0.7, 0.8, 1.0 };
    for (size_t i = 1; i < sizes.size(); ++i) {
        INFO(type << " from " << sizes[i - 1] << " to " << sizes[i]);
        CHECK(NozzleFilament::flow_factor(type, support, sizes[i]) > NozzleFilament::flow_factor(type, support, sizes[i - 1]));
        CHECK(NozzleFilament::pressure_advance_factor(type, support, sizes[i]) < NozzleFilament::pressure_advance_factor(type, support, sizes[i - 1]));
    }
}

TEST_CASE("Unset, unlimited and nil values are not scaled", "[NozzleFilamentScaling]")
{
    DynamicPrintConfig config;
    config.set_key_value("filament_type", new ConfigOptionStrings({ "PLA" }));
    config.set_key_value("filament_max_volumetric_speed", new ConfigOptionFloats({ 20., 30. }));
    config.set_key_value("filament_max_external_volumetric_speed", new ConfigOptionFloats({ 0. }));
    config.set_key_value("filament_ramming_volumetric_speed", new ConfigOptionFloatsNullable({ -1. }));
    config.set_key_value("filament_flush_volumetric_speed", new ConfigOptionFloatsNullable({ ConfigOptionFloatsNullable::nil_value() }));
    config.set_key_value("pressure_advance", new ConfigOptionFloats({ 0.02 }));
    config.set_key_value("filament_multitool_ramming_flow", new ConfigOptionFloats({ 10. }));

    SECTION("every column of a set value scales") {
        CHECK(NozzleFilament::scale_filament_config(config, 0.4, 0.2));
        const std::vector<double> &speeds = config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values;
        REQUIRE(speeds.size() == 2);
        CHECK_THAT(speeds[0], WithinAbs(expected_flow("PLA", 20., 0.4, 0.2), 1e-9));
        CHECK_THAT(speeds[1], WithinAbs(expected_flow("PLA", 30., 0.4, 0.2), 1e-9));
        // Both above the ceiling at 0.2 mm.
        CHECK_THAT(speeds[1], WithinAbs(NozzleFilament::flow_ceiling("PLA", false, 0.2), 1e-9));
        CHECK_THAT(config.opt_float("pressure_advance", 0), WithinAbs(expected_pressure_advance("PLA", 0.02, 0.4, 0.2), 1e-9));
        CHECK_THAT(config.opt_float("filament_multitool_ramming_flow", 0), WithinAbs(expected_flow("PLA", 10., 0.4, 0.2), 1e-9));
        // 0: no limit; -1: the maximum volumetric speed; nil: the default.
        CHECK_THAT(config.opt_float("filament_max_external_volumetric_speed", 0), WithinAbs(0., 1e-12));
        CHECK_THAT(config.option<ConfigOptionFloatsNullable>("filament_ramming_volumetric_speed")->values.front(), WithinAbs(-1., 1e-12));
        CHECK(config.option<ConfigOptionFloatsNullable>("filament_flush_volumetric_speed")->is_nil(0));
    }

    SECTION("a kept column stays, the others scale") {
        CHECK(NozzleFilament::scale_filament_config(config, 0.4, 0.2, { { "filament_max_volumetric_speed", { 1 } } }));
        const std::vector<double> &speeds = config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values;
        REQUIRE(speeds.size() == 2);
        CHECK_THAT(speeds[0], WithinAbs(expected_flow("PLA", 20., 0.4, 0.2), 1e-9));
        CHECK_THAT(speeds[1], WithinAbs(30., 1e-12));
    }

    SECTION("a kept key stays") {
        CHECK(NozzleFilament::scale_filament_config(config, 0.4, 0.8, { { "pressure_advance", { 0 } } }));
        CHECK_THAT(config.opt_float("pressure_advance", 0), WithinAbs(0.02, 1e-12));
        CHECK_THAT(config.opt_float("filament_max_volumetric_speed", 0), WithinAbs(expected_flow("PLA", 20., 0.4, 0.8), 1e-9));
        CHECK(config.opt_float("filament_max_volumetric_speed", 0) > 20.);
    }

    SECTION("nothing to scale reports no change") {
        const DynamicPrintConfig before = config;
        CHECK_FALSE(NozzleFilament::scale_filament_config(config, 0.4, 0.4));
        CHECK_FALSE(NozzleFilament::scale_filament_config(config, 0.4, 0.2, every_column(config)));
        CHECK(config == before);
    }
}

TEST_CASE("A filament on a nozzle its preset was not made for slices with scaled values", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    const std::vector<double> sizes { 0.4, 0.2, 0.6, 0.8 };
    select_u1(*bundle, sizes, { ONLY_04, ONLY_04, ONLY_04, ONLY_04 });
    const Preset &preset = filament(*bundle, ONLY_04);
    const std::string type = preset.config.option<ConfigOptionStrings>("filament_type")->values.front();
    const double speed = first_value(preset, "filament_max_volumetric_speed");
    const double pa    = first_value(preset, "pressure_advance");
    REQUIRE(speed > 0.);
    REQUIRE(pa > 0.);
    for (const char *size : { "0.2", "0.6", "0.8" }) {
        INFO(size);
        REQUIRE(NozzleFilament::size_version(*bundle, preset, u1_machine(*bundle, size), std::stod(size)) == nullptr);
    }

    const bool                               apply_extruder = GENERATE(false, true);
    std::vector<NozzleFilament::SlotScaling> scalings;
    const DynamicPrintConfig printed = bundle->full_config_for_print(apply_extruder, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == sizes.size());
    for (size_t slot = 0; slot < sizes.size(); ++slot) {
        INFO("slot " << slot << " on " << sizes[slot] << " mm, apply_extruder " << apply_extruder);
        CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", slot), WithinAbs(expected_flow(type, speed, 0.4, sizes[slot]), 1e-9));
        CHECK_THAT(slot_value(printed, "pressure_advance", slot), WithinAbs(expected_pressure_advance(type, pa, 0.4, sizes[slot]), 1e-9));
        // The caller learns which slots were scaled, and to what size.
        CHECK_THAT(scalings[slot].from, WithinAbs(sizes[slot] == 0.4 ? 0. : 0.4, 1e-12));
        if (sizes[slot] != 0.4)
            CHECK_THAT(scalings[slot].to, WithinAbs(sizes[slot], 1e-12));
        CHECK_FALSE(scalings[slot].filled);
    }
    CHECK(slot_value(printed, "filament_max_volumetric_speed", 1) < speed);
    CHECK(slot_value(printed, "pressure_advance", 1) > pa);

    // What the presets and the project keep is not scaled.
    for (const DynamicPrintConfig &plain : { bundle->full_config(apply_extruder), bundle->full_config_secure() })
        for (size_t slot = 0; slot < sizes.size(); ++slot) {
            INFO("slot " << slot);
            CHECK_THAT(slot_value(plain, "filament_max_volumetric_speed", slot), WithinAbs(speed, 1e-12));
            CHECK_THAT(slot_value(plain, "pressure_advance", slot), WithinAbs(pa, 1e-12));
        }
}

TEST_CASE("A filament holding the preset for its nozzle size is not scaled", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    select_u1(*bundle, { 0.4, 0.2, 0.6, 0.8 }, { PLA_04, PLA_02, PLA_06, PLA_08 });
    std::vector<NozzleFilament::SlotScaling> scalings;
    const DynamicPrintConfig printed = bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    const DynamicPrintConfig plain   = bundle->full_config(false);
    CHECK(std::none_of(scalings.begin(), scalings.end(), [](const NozzleFilament::SlotScaling &slot) { return slot.from > 0.; }));
    for (const std::string &key : NozzleFilament::scaled_keys()) {
        INFO(key);
        REQUIRE(printed.option(key) != nullptr);
        CHECK(*printed.option(key) == *plain.option(key));
    }
}

TEST_CASE("A filament whose maker has a profile for the nozzle size is not scaled", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    select_u1(*bundle, { 0.4, 0.2, 0.6, 0.8 }, { PLA_04, PLA_04, PLA_04, PLA_04 });
    std::vector<NozzleFilament::SlotScaling> scalings;
    const DynamicPrintConfig printed = bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    const DynamicPrintConfig plain   = bundle->full_config(false);
    REQUIRE(scalings.size() == 4);
    CHECK(std::none_of(scalings.begin(), scalings.end(), [](const NozzleFilament::SlotScaling &slot) { return slot.from > 0.; }));
    for (const std::string &key : NozzleFilament::scaled_keys()) {
        INFO(key);
        REQUIRE(printed.option(key) != nullptr);
        CHECK(*printed.option(key) == *plain.option(key));
    }

    const Preset &preset = filament(*bundle, PLA_04);
    for (const auto &[size, name] : std::vector<std::pair<std::string, std::string>>{ { "0.2", PLA_02 }, { "0.6", PLA_06 }, { "0.8", PLA_08 } }) {
        INFO(size);
        const Preset *version = NozzleFilament::size_version(*bundle, preset, u1_machine(*bundle, size), std::stod(size));
        REQUIRE(version != nullptr);
        CHECK(version->name == name);
    }
}

TEST_CASE("Only the nozzle sizes the maker has no profile for are scaled", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    select_u1(*bundle, { 0.4, 0.2, 0.6, 0.8 }, { PLA_CF_04, PLA_CF_04, PLA_CF_04, PLA_CF_04 });
    const Preset &preset = filament(*bundle, PLA_CF_04);
    REQUIRE(NozzleFilament::size_version(*bundle, preset, u1_machine(*bundle, "0.2"), 0.2) == nullptr);
    REQUIRE(NozzleFilament::size_version(*bundle, preset, u1_machine(*bundle, "0.6"), 0.6) != nullptr);
    std::vector<NozzleFilament::SlotScaling> scalings;
    const DynamicPrintConfig printed = bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == 4);
    CHECK_THAT(scalings[0].from, WithinAbs(0., 1e-12));
    CHECK_THAT(scalings[1].from, WithinAbs(0.4, 1e-12));
    CHECK_THAT(scalings[1].to, WithinAbs(0.2, 1e-12));
    CHECK(scalings[1].filled);
    CHECK_THAT(scalings[2].from, WithinAbs(0., 1e-12));
    CHECK_THAT(scalings[3].from, WithinAbs(0., 1e-12));
    CHECK(slot_value(printed, "filament_max_volumetric_speed", 1) < first_value(preset, "filament_max_volumetric_speed"));
    CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", 2), WithinAbs(first_value(preset, "filament_max_volumetric_speed"), 1e-12));
}

TEST_CASE("Fiber and wood filled filaments are told by their type or a word of their name", "[NozzleFilamentScaling]")
{
    const auto [type, name, filled] = GENERATE(table<std::string, std::string, bool>({
        { "PLA-CF", "Snapmaker PLA-CF @U1 0.4 nozzle", true },
        { "PA6-GF", "Generic PA6-GF", true },
        { "HPP4GF25", "Fiberon HPP4", true },
        { "PC", "LHS PC CF", true },
        { "ABS", "Eryone ABS-GF @base", true },
        { "PLA", "Generic PLA @U1 0.4 nozzle", false },
        { "PETG", "GFX PETG", false },
        { "TPU", "Flex @CF printer", false },
        { "PLA", "Snapmaker PLA Wood @U1 0.4 nozzle", true },
        { "PLA", "SUNLU Wood PLA @base", true },
        { "PLA", "Driftwood PLA", false },
        { "PLA", "Woodland Green PLA", false },
        { "PP", "FILL3D PPCF @System", true },
        { "PETG", "Fiberon PETG-rCF", true },
        { "PC", "addnorth PC BLend HT LCF", false },
        { "PA", "Generic PA CF20", true },
    }));
    INFO(type << " / " << name);
    CHECK(NozzleFilament::filled_filament(type, name) == filled);
}

TEST_CASE("Every slot is rated with the option off, and nothing is scaled", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    // One filament takes the single-slot path, here on the 0.2 mm extruder; four the per-slot one.
    const size_t slots = GENERATE(size_t(1), size_t(4));
    CAPTURE(slots);
    const std::vector<double> sizes = slots == 1 ? std::vector<double>{ 0.2, 0.4, 0.4, 0.4 } : std::vector<double>{ 0.4, 0.2, 0.6, 0.8 };
    select_u1(*bundle, sizes, std::vector<std::string>(slots, ONLY_04));
    bundle->filament_nozzle_scaling = false;
    std::vector<NozzleFilament::SlotScaling> scalings { { 0.4, 0.2, {} } };
    const DynamicPrintConfig printed = bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    const DynamicPrintConfig plain   = bundle->full_config(false);
    REQUIRE(scalings.size() == slots);
    for (size_t slot = 0; slot < slots; ++slot) {
        INFO("slot " << slot << " on " << sizes[slot] << " mm");
        const bool home = std::abs(sizes[slot] - 0.4) < 1e-9;
        CHECK_THAT(scalings[slot].from, WithinAbs(0., 1e-12));
        CHECK_THAT(scalings[slot].to, WithinAbs(sizes[slot], 1e-12));
        // Made for 0.4 mm, with no profile of the maker for the other sizes.
        CHECK_THAT(scalings[slot].made_for, WithinAbs(home ? 0. : 0.4, 1e-12));
        CHECK(scalings[slot].unadapted == !home);
        CHECK_FALSE(scalings[slot].version);
    }
    for (const std::string &key : NozzleFilament::scaled_keys()) {
        INFO(key);
        CHECK(*printed.option(key) == *plain.option(key));
    }
}

TEST_CASE("A fiber or wood filament on a nozzle below 0.4 mm is flagged with the option on or off", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    const std::string name    = GENERATE(as<std::string>{}, PLA_CF_04, WOOD_04);
    const bool        scaling = GENERATE(false, true);
    CAPTURE(name, scaling);
    const std::vector<double> sizes { 0.4, 0.2, 0.6, 0.8 };
    select_u1(*bundle, sizes, { name, name, name, name });
    bundle->filament_nozzle_scaling = scaling;
    std::vector<NozzleFilament::SlotScaling> scalings;
    bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == sizes.size());
    for (size_t slot = 0; slot < sizes.size(); ++slot) {
        INFO("slot " << slot << " on " << sizes[slot] << " mm");
        CHECK(scalings[slot].filled == (sizes[slot] < 0.4));
    }
}

TEST_CASE("A fiber filament on the small nozzle its maker made its preset for is not flagged", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    // A profile of the material for the 0.2 mm nozzle, which the U1 profiles lack.
    const std::string     cf_02  = "Snapmaker PLA-CF @U1 0.2 nozzle";
    DynamicPrintConfig    config = filament(*bundle, PLA_CF_04).config;
    const VendorProfile  *vendor = filament(*bundle, PLA_CF_04).vendor;
    config.option<ConfigOptionStrings>("compatible_printers", true)->values = { "Snapmaker U1 (0.2 nozzle)" };
    Preset &preset    = bundle->filaments.load_preset(std::string(), cf_02, std::move(config), false);
    preset.is_visible = true;
    preset.is_system  = true;
    preset.vendor     = vendor;

    select_u1(*bundle, { 0.4, 0.2, 0.2, 0.4 }, { PLA_CF_04, cf_02, PLA_CF_04, PLA_CF_04 });
    std::vector<NozzleFilament::SlotScaling> scalings;
    bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == 4);
    CHECK_FALSE(scalings[1].filled);
    // The preset made for 0.4 mm on the other 0.2 mm nozzle is.
    CHECK(scalings[2].filled);
}

TEST_CASE("A fiber filament made from the maker's unfilled profile for the small nozzle is flagged", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    // Saved from the 0.2 mm PLA as a carbon fiber one, by name or by type.
    add_user_filament(*bundle, "My PLA-CF", PLA_02, { "Snapmaker U1 (0.2 nozzle)" });
    add_user_filament(*bundle, "My fine PLA", PLA_02, { "Snapmaker U1 (0.2 nozzle)" });
    filament(*bundle, "My fine PLA").config.option<ConfigOptionStrings>("filament_type", true)->values = { "PLA-CF" };
    select_u1(*bundle, { 0.4, 0.2, 0.2, 0.2 }, { PLA_04, "My PLA-CF", "My fine PLA", PLA_02 });
    std::vector<NozzleFilament::SlotScaling> scalings;
    bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == 4);
    CHECK(scalings[1].filled);
    CHECK(scalings[2].filled);
    CHECK_FALSE(scalings[3].filled);
}

TEST_CASE("A system preset made for another nozzle size is not scaled where the maker has a profile for the extruder's size", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    const bool follow = GENERATE(false, true);
    CAPTURE(follow);
    // The 0.4 mm preset on the 0.6 mm extruder; the 0.6 mm one exists.
    select_u1(*bundle, { 0.4, 0.6, 0.4, 0.4 }, { PLA_04, PLA_04, PLA_04, PLA_04 });
    bundle->nozzle_filament_enabled = follow;
    std::vector<NozzleFilament::SlotScaling> scalings;
    bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == 4);
    CHECK(scalings[1].version);
    CHECK_THAT(scalings[1].made_for, WithinAbs(0.4, 1e-12));
    CHECK_THAT(scalings[1].from, WithinAbs(0., 1e-12));
    CHECK(scalings[1].unadapted);
}

TEST_CASE("A system preset that keeps its unsaved changes on another nozzle size is unadapted", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    // The 0.4 mm preset on the 0.6 mm extruder, named by no other slot; the 0.6 mm one exists.
    select_u1(*bundle, { 0.6, 0.4, 0.4, 0.4 }, { PLA_04, ONLY_04, ONLY_04, ONLY_04 });
    bundle->nozzle_filament_enabled = true;
    bundle->filaments.get_edited_preset().config.option<ConfigOptionInts>("nozzle_temperature")->values[0] += 5;
    REQUIRE(bundle->filaments.current_is_dirty());
    const std::vector<NozzleFilament::SlotTarget> targets = bundle->nozzle_filament_targets();
    const auto kept = std::find_if(targets.begin(), targets.end(), [](const NozzleFilament::SlotTarget &target) { return target.slot == 0; });
    REQUIRE(kept != targets.end());
    // The follow rule keeps it.
    CHECK_FALSE(kept->switches());
    std::vector<NozzleFilament::SlotScaling> scalings;
    bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == 4);
    CHECK(scalings[0].version);
    CHECK_THAT(scalings[0].from, WithinAbs(0., 1e-12));
    CHECK(scalings[0].unadapted);
}

TEST_CASE("A user preset is the user's own on the extruders it fits when presets follow the nozzle size, and everywhere otherwise", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    // Both made from the 0.4 mm preset of a material without a 0.6 mm one.
    add_user_filament(*bundle, "My PLA @0.6", ONLY_04, { "Snapmaker U1 (0.6 nozzle)" });
    add_user_filament(*bundle, "My PLA @0.4", ONLY_04, { U1_04 });
    const bool follow = GENERATE(false, true);
    CAPTURE(follow);
    select_u1(*bundle, { 0.4, 0.6, 0.6, 0.8 }, { ONLY_04, "My PLA @0.6", "My PLA @0.4", "My PLA @0.6" });
    bundle->nozzle_filament_enabled = follow;
    std::vector<NozzleFilament::SlotScaling> scalings;
    bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == 4);
    // Made for the size it is pinned to.
    CHECK_THAT(scalings[1].made_for, WithinAbs(0.6, 1e-12));
    CHECK_THAT(scalings[2].made_for, WithinAbs(0.4, 1e-12));
    CHECK_THAT(scalings[3].made_for, WithinAbs(0.6, 1e-12));
    CHECK_FALSE(scalings[1].unadapted);
    // Pinned to another machine preset: not the user's own there while presets follow the nozzle size.
    CHECK(scalings[2].unadapted == follow);
    CHECK(scalings[3].unadapted == follow);
}

TEST_CASE("A user preset made for another nozzle size is unadapted also where the maker has a profile for the extruder's size", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    add_user_filament(*bundle, "My PLA", PLA_04, { U1_04 });
    const bool follow = GENERATE(false, true);
    CAPTURE(follow);
    // The follow rule keeps a user preset without a counterpart for the 0.6 mm extruder.
    select_u1(*bundle, { 0.4, 0.6, 0.4, 0.4 }, { PLA_04, "My PLA", PLA_04, PLA_04 });
    bundle->nozzle_filament_enabled = follow;
    std::vector<NozzleFilament::SlotScaling> scalings;
    bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == 4);
    CHECK(scalings[1].version);
    CHECK_THAT(scalings[1].from, WithinAbs(0., 1e-12));
    CHECK(scalings[1].unadapted == follow);
}

TEST_CASE("A slot printed by another extruder than the follow rule assigns is not unadapted while presets follow the nozzle size", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    const bool follow = GENERATE(false, true);
    CAPTURE(follow);
    // The plate's manual map sends filaments 2 and 5 to the 0.6 mm extruder 1; the follow rule has filament 2 on extruder 2 and filament 5 on none.
    select_u1(*bundle, { 0.6, 0.4, 0.4, 0.4 }, std::vector<std::string>(5, ONLY_04));
    bundle->nozzle_filament_enabled = follow;
    std::vector<NozzleFilament::SlotScaling> scalings;
    bundle->full_config_for_print(false, std::vector<int>{ 1, 1, 3, 4, 1 }, std::nullopt, nullptr, fmmManual, &scalings);
    REQUIRE(scalings.size() == 5);
    CHECK(scalings[0].unadapted);
    CHECK(scalings[1].unadapted == !follow);
    CHECK(scalings[4].unadapted == !follow);
    CHECK_FALSE(scalings[2].unadapted);
}

TEST_CASE("Values the user set are not scaled", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    const Preset &system = filament(*bundle, ONLY_04);
    const std::string type  = system.config.option<ConfigOptionStrings>("filament_type")->values.front();
    const double      speed = first_value(system, "filament_max_volumetric_speed");
    const double      pa    = first_value(system, "pressure_advance");

    SECTION("an unsaved change") {
        select_u1(*bundle, { 0.2, 0.4, 0.4, 0.4 }, { ONLY_04, ONLY_04, ONLY_04, ONLY_04 });
        bundle->filaments.get_edited_preset().config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values = { 1.5 };
        const DynamicPrintConfig printed = bundle->full_config_for_print(false);
        CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", 0), WithinAbs(1.5, 1e-12));
        CHECK_THAT(slot_value(printed, "pressure_advance", 0), WithinAbs(expected_pressure_advance(type, pa, 0.4, 0.2), 1e-9));
    }

    SECTION("a value of a user preset") {
        DynamicPrintConfig config = system.config;
        config.option<ConfigOptionString>("inherits", true)->value = ONLY_04;
        config.option<ConfigOptionFloats>("pressure_advance")->values = { 0.11 };
        bundle->filaments.load_preset(std::string(), "My PLA", std::move(config), /*select=*/false).is_visible = true;
        select_u1(*bundle, { 0.4, 0.2, 0.4, 0.4 }, { ONLY_04, "My PLA", ONLY_04, ONLY_04 });
        const DynamicPrintConfig printed = bundle->full_config_for_print(false);
        CHECK_THAT(slot_value(printed, "pressure_advance", 1), WithinAbs(0.11, 1e-12));
        CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", 1), WithinAbs(expected_flow(type, speed, 0.4, 0.2), 1e-9));
    }

    SECTION("a user preset is rated against the saved parent, not its unsaved changes") {
        DynamicPrintConfig config = system.config;
        config.option<ConfigOptionString>("inherits", true)->value = ONLY_04;
        config.option<ConfigOptionFloats>("pressure_advance")->values = { 0.11 };
        bundle->filaments.load_preset(std::string(), "My PLA", std::move(config), /*select=*/false).is_visible = true;
        select_u1(*bundle, { 0.4, 0.2, 0.4, 0.4 }, { ONLY_04, "My PLA", ONLY_04, ONLY_04 });
        // The selected parent holds the same pressure advance and another speed, unsaved.
        DynamicPrintConfig &parent = bundle->filaments.get_edited_preset().config;
        parent.option<ConfigOptionFloats>("pressure_advance")->values              = { 0.11 };
        parent.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values = { speed + 5. };
        const DynamicPrintConfig printed = bundle->full_config_for_print(false);
        CHECK_THAT(slot_value(printed, "pressure_advance", 1), WithinAbs(0.11, 1e-12));
        CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", 1), WithinAbs(expected_flow(type, speed, 0.4, 0.2), 1e-9));
    }

    SECTION("a user preset saved on another printer keeps the size of its parent") {
        // Saving pins the list to the printer of the moment; the values stay the 0.4 mm parent's.
        DynamicPrintConfig config = system.config;
        config.option<ConfigOptionString>("inherits", true)->value = ONLY_04;
        config.option<ConfigOptionStrings>("compatible_printers", true)->values = { "Snapmaker U1 (0.2 nozzle)" };
        bundle->filaments.load_preset(std::string(), "My PLA", std::move(config), /*select=*/false).is_visible = true;
        select_u1(*bundle, { 0.4, 0.2, 0.4, 0.4 }, { ONLY_04, "My PLA", ONLY_04, ONLY_04 });
        const DynamicPrintConfig printed = bundle->full_config_for_print(false);
        CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", 1), WithinAbs(expected_flow(type, speed, 0.4, 0.2), 1e-9));
        CHECK_THAT(slot_value(printed, "pressure_advance", 1), WithinAbs(expected_pressure_advance(type, pa, 0.4, 0.2), 1e-9));
    }

    SECTION("every value of a preset without a system parent") {
        DynamicPrintConfig config = system.config;
        config.option<ConfigOptionString>("inherits", true)->value.clear();
        bundle->filaments.load_preset(std::string(), "Own PLA", std::move(config), /*select=*/false).is_visible = true;
        select_u1(*bundle, { 0.4, 0.2, 0.4, 0.4 }, { ONLY_04, "Own PLA", ONLY_04, ONLY_04 });
        std::vector<NozzleFilament::SlotScaling> scalings;
        const DynamicPrintConfig printed = bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
        CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", 1), WithinAbs(speed, 1e-12));
        CHECK_THAT(slot_value(printed, "pressure_advance", 1), WithinAbs(pa, 1e-12));
        REQUIRE(scalings.size() == 4);
        CHECK_THAT(scalings[1].from, WithinAbs(0., 1e-12));
    }

    SECTION("only the High Flow column the user set") {
        select_u1(*bundle, { 0.2, 0.4, 0.4, 0.4 }, { ONLY_04, ONLY_04, ONLY_04, ONLY_04 });
        DynamicPrintConfig &edited = bundle->filaments.get_edited_preset().config;
        REQUIRE(filament_variants(edited).size() == 1);
        // The added column copies the Standard one: nothing of it is the user's yet.
        REQUIRE(filament_add_variant_column(edited, "Direct Drive High Flow"));
        std::vector<double> speeds = slot_columns(bundle->full_config_for_print(false), "filament_max_volumetric_speed", 0);
        REQUIRE(speeds.size() == 2);
        CHECK_THAT(speeds[0], WithinAbs(expected_flow(type, speed, 0.4, 0.2), 1e-9));
        CHECK_THAT(speeds[1], WithinAbs(expected_flow(type, speed, 0.4, 0.2), 1e-9));

        edited.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values[1] = 30.;
        speeds = slot_columns(bundle->full_config_for_print(false), "filament_max_volumetric_speed", 0);
        REQUIRE(speeds.size() == 2);
        CHECK_THAT(speeds[0], WithinAbs(expected_flow(type, speed, 0.4, 0.2), 1e-9));
        CHECK_THAT(speeds[1], WithinAbs(30., 1e-12));
    }
}

TEST_CASE("A slot is reported as scaled only when one of its values changes", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    // One filament takes the single-slot path, four the per-slot one; slot 1 is on the 0.2 mm extruder.
    const size_t slots = GENERATE(size_t(1), size_t(4));
    CAPTURE(slots);
    select_u1(*bundle, { 0.2, 0.4, 0.4, 0.4 }, std::vector<std::string>(slots, ONLY_04));
    std::vector<NozzleFilament::SlotScaling> scalings;
    bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == slots);
    CHECK_THAT(scalings[0].from, WithinAbs(0.4, 1e-12));
    CHECK_THAT(scalings[0].to, WithinAbs(0.2, 1e-12));
    const Preset &edited = bundle->filaments.get_edited_preset();
    CHECK_THAT(NozzleFilament::slot_scaling(*bundle, NozzleFilament::head_state(*bundle), edited, 0, 0.2).from, WithinAbs(0.4, 1e-12));

    // Every value the scaling would change set by the user: the slot keeps them all.
    for (const std::string &key : NozzleFilament::scaled_keys())
        if (auto *values = dynamic_cast<ConfigOptionVector<double> *>(bundle->filaments.get_edited_preset().config.option(key)); values != nullptr)
            for (double &value : values->values)
                value += 1.;
    bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == slots);
    CHECK_THAT(scalings[0].from, WithinAbs(0., 1e-12));
    CHECK_THAT(NozzleFilament::slot_scaling(*bundle, NozzleFilament::head_state(*bundle), edited, 0, 0.2).from, WithinAbs(0., 1e-12));
}

TEST_CASE("A filament preset that restricts no printer is scaled from 0.4 mm", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    add_library_filament(*bundle, "Library PLA", PLA_08);
    const Preset     &preset = filament(*bundle, "Library PLA");
    const std::string type   = preset.config.option<ConfigOptionStrings>("filament_type")->values.front();
    const double      speed  = first_value(preset, "filament_max_volumetric_speed");

    const std::vector<double> sizes { 0.4, 0.2, 0.6, 0.8 };
    select_u1(*bundle, sizes, { "Library PLA", "Library PLA", "Library PLA", "Library PLA" });
    const DynamicPrintConfig printed = bundle->full_config_for_print(false);
    for (size_t slot = 0; slot < sizes.size(); ++slot) {
        INFO("slot " << slot << " on " << sizes[slot] << " mm");
        CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", slot), WithinAbs(expected_flow(type, speed, 0.4, sizes[slot]), 1e-9));
    }
    CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", 0), WithinAbs(speed, 1e-12));
}

TEST_CASE("A filament preset that restricts no printer is made for no nozzle size", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    add_library_filament(*bundle, "Library PLA", PLA_08);
    const std::vector<double> sizes { 0.4, 0.2, 0.6, 0.8 };
    select_u1(*bundle, sizes, { "Library PLA", "Library PLA", "Library PLA", "Library PLA" });
    std::vector<NozzleFilament::SlotScaling> scalings;
    bundle->full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
    REQUIRE(scalings.size() == sizes.size());
    for (size_t slot = 0; slot < sizes.size(); ++slot) {
        INFO("slot " << slot << " on " << sizes[slot] << " mm");
        const bool home = std::abs(sizes[slot] - 0.4) < 1e-9;
        CHECK_THAT(scalings[slot].made_for, WithinAbs(0., 1e-12));
        CHECK_FALSE(scalings[slot].unadapted);
        // Still scaled from 0.4 mm with the option on.
        CHECK_THAT(scalings[slot].from, WithinAbs(home ? 0. : 0.4, 1e-12));
    }
}

TEST_CASE("A manual map decides the nozzle of a filament, also one given for the plate", "[NozzleFilamentScaling]")
{
    auto bundle = load_snapmaker_bundle();
    select_u1(*bundle, { 0.4, 0.2, 0.4, 0.4 }, { ONLY_04, ONLY_04 });
    const Preset &preset = filament(*bundle, ONLY_04);
    const double  speed  = first_value(preset, "filament_max_volumetric_speed");
    const std::vector<int> swapped { 2, 1 };

    SECTION("automatic: filament i on extruder i") {
        const DynamicPrintConfig printed = bundle->full_config_for_print(false, swapped);
        CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", 0), WithinAbs(speed, 1e-12));
        CHECK(slot_value(printed, "filament_max_volumetric_speed", 1) < speed);
    }
    SECTION("manual in the project") {
        bundle->project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value = fmmManual;
        const DynamicPrintConfig printed = bundle->full_config_for_print(false, swapped);
        CHECK(slot_value(printed, "filament_max_volumetric_speed", 0) < speed);
        CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", 1), WithinAbs(speed, 1e-12));
    }
    SECTION("manual on the plate") {
        const DynamicPrintConfig printed = bundle->full_config_for_print(false, swapped, std::nullopt, nullptr, fmmManual);
        CHECK(slot_value(printed, "filament_max_volumetric_speed", 0) < speed);
        CHECK_THAT(slot_value(printed, "filament_max_volumetric_speed", 1), WithinAbs(speed, 1e-12));
    }
}

TEST_CASE("A filament of another brand on a nozzle of another size is scaled once its extruder is known", "[NozzleFilamentScaling]")
{
    PresetBundle library;
    library.load_vendor_configs_from_json(PROFILES_DIR, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                          ForwardCompatibilitySubstitutionRule::EnableSilent, nullptr, /*allow_cache=*/false);
    PresetBundle bundle;
    bundle.load_vendor_configs_from_json(PROFILES_DIR, "BBL", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent, &library,
                                         /*allow_cache=*/false);
    REQUIRE(bundle.printers.select_preset_by_name("Bambu Lab H2D 0.4 nozzle", true));
    // Bambu has no profile of it for 0.2 mm.
    const std::string pla = "Bambu PLA-CF @BBL H2D 0.4 nozzle";
    REQUIRE(bundle.filaments.select_preset_by_name(pla, true));
    auto *diameters = bundle.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    REQUIRE(diameters != nullptr);
    REQUIRE(diameters->values.size() == 2);
    diameters->values = { 0.4, 0.2 };
    bundle.filament_presets = { pla, pla };
    bundle.project_config.option<ConfigOptionInts>("filament_map", true)->values = { 1, 2 };
    bundle.filament_nozzle_scaling = true;
    const Preset *preset = bundle.filaments.find_preset(pla, false, true);
    REQUIRE(preset != nullptr);
    const auto *speeds = preset->config.option<ConfigOptionFloats>("filament_max_volumetric_speed");
    REQUIRE(speeds != nullptr);
    const std::string type = preset->config.option<ConfigOptionStrings>("filament_type")->values.front();

    SECTION("grouped while slicing: not scaled") {
        bundle.project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = fmmAutoForFlush;
        CHECK(*bundle.full_config_for_print(false).option("filament_max_volumetric_speed") ==
              *bundle.full_config(false).option("filament_max_volumetric_speed"));
    }
    SECTION("mapped by hand: every variant of the filament on the 0.2 mm nozzle") {
        bundle.project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = fmmManual;
        std::vector<NozzleFilament::SlotScaling> scalings;
        const DynamicPrintConfig printed = bundle.full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
        REQUIRE(scalings.size() == 2);
        CHECK(scalings[1].filled);
        const auto *self   = printed.option<ConfigOptionInts>("filament_self_index");
        const auto *values = printed.option<ConfigOptionFloats>("filament_max_volumetric_speed");
        REQUIRE(self != nullptr);
        REQUIRE(values != nullptr);
        REQUIRE(self->values.size() == values->values.size());
        std::map<int, size_t> columns;
        for (size_t i = 0; i < values->values.size(); ++i) {
            const int    slot   = self->values[i];
            const size_t column = columns[slot]++;
            REQUIRE(column < speeds->values.size());
            const double own = speeds->values[column];
            INFO("column " << column << " of filament " << slot);
            if (slot == 1)
                CHECK_THAT(values->values[i], WithinAbs(own, 1e-12));
            else
                CHECK_THAT(values->values[i], WithinAbs(expected_flow(type, own, 0.4, 0.2), 1e-9));
        }
    }
    SECTION("mapped by hand, with a profile of the brand for 0.2 mm: not scaled") {
        const std::string basic = "Bambu PLA Basic @BBL H2D";
        REQUIRE(bundle.filaments.select_preset_by_name(basic, true));
        bundle.filament_presets = { basic, basic };
        bundle.project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = fmmManual;
        std::vector<NozzleFilament::SlotScaling> scalings;
        const DynamicPrintConfig printed = bundle.full_config_for_print(false, std::nullopt, std::nullopt, nullptr, std::nullopt, &scalings);
        REQUIRE(scalings.size() == 2);
        CHECK_THAT(scalings[1].from, WithinAbs(0., 1e-12));
        CHECK(*printed.option("filament_max_volumetric_speed") == *bundle.full_config(false).option("filament_max_volumetric_speed"));
    }
}
