#pragma once

// Snapmaker Orca: flow values of filaments scaled to their extruder's nozzle size while slicing (preference "filament_nozzle_scaling").

#include "PrintConfig.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Slic3r {

class Preset;
class PresetBundle;

namespace NozzleFilament {

struct State;

// The size a preset that restricts no printer counts as made for.
constexpr double reference_nozzle_size = 0.4;

// Factors on the value at 0.4 mm (1 there). `support`: a soluble filament.
double flow_factor(const std::string &filament_type, bool support, double nozzle_size);
double pressure_advance_factor(const std::string &filament_type, bool support, double nozzle_size);
// Upper bound of a scaled volumetric speed in mm3/s below 0.4 mm; 0 (none) from 0.4 up.
double flow_ceiling(const std::string &filament_type, bool support, double nozzle_size);

const std::set<std::string> &scaled_keys();

// The size the values of `filament` (its system ancestor's) were made for, on `machine`; 0 when made for `nozzle_size`.
double scaling_source_size(const PresetBundle &bundle, const Preset &filament, const Preset &machine, double nozzle_size);

// Per key of scaled_keys(), the columns that differ from the system ancestor; all without one.
using KeptColumns = std::map<std::string, std::set<size_t>>;
KeptColumns user_set_columns(const PresetBundle &bundle, const Preset &filament);

// Scales the columns of the keys of scaled_keys() but `kept` from nozzle size `from` to `to`; true when a value changed.
bool scale_filament_config(DynamicPrintConfig &filament, double from, double to, const KeptColumns &kept = {});

// The maker's profile of `filament` for `nozzle_size` on `machine` (version_for()); a slot with one is not scaled.
const Preset *size_version(const PresetBundle &bundle, const Preset &filament, const Preset &machine, double nozzle_size);

// Carbon or glass fiber filled: "CF" or "GF" in the filament type ("PA6-GF") or as a word of the name ("PC CF").
bool fiber_filled(const std::string &filament_type, const std::string &name);

struct SlotScaling
{
    double      from { 0. }; // 0: the slot is not scaled
    double      to { 0. };
    KeptColumns kept;
    bool        fiber { false }; // fiber_filled()
};
// The machine preset of extruder `head`: the Snapmaker head's, else the printer model's of `size`, else the printer.
const Preset &extruder_machine(const PresetBundle &bundle, const State &heads, size_t head, double size);
// `filament` on extruder `head` of `nozzle_size`, `heads` from head_state(); `from` 0 when no value changes.
SlotScaling slot_scaling(const PresetBundle &bundle, const State &heads, const Preset &filament, size_t head, double nozzle_size);
// Per slot, by the extruders of the 1-based `filament_maps` under `map_mode` (the project's when unset).
std::vector<SlotScaling> slot_scalings(const PresetBundle &bundle, const DynamicPrintConfig &full, const std::vector<const Preset *> &slot_presets,
                                       const std::vector<int> &filament_maps, std::optional<FilamentMapMode> map_mode = std::nullopt);

} // namespace NozzleFilament
} // namespace Slic3r
