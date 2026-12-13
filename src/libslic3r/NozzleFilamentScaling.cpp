#include "NozzleFilamentScaling.hpp"

#include "FilamentFlowColumns.hpp"
#include "NozzleFilamentPresets.hpp"
#include "Preset.hpp"
#include "PresetBundle.hpp"
#include "PrintConfig.hpp"

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <array>
#include <cmath>

namespace Slic3r { namespace NozzleFilament {

namespace {

enum class Group { Pla, Petg, Abs, Engineering, Flexible, Support, Other };

Group group_of(const std::string &filament_type, bool support)
{
    if (support)
        return Group::Support;
    const std::string type   = boost::algorithm::to_upper_copy(filament_type);
    auto              starts = [&type](const char *prefix) { return boost::algorithm::starts_with(type, prefix); };
    if (starts("TPU") || starts("TPE") || starts("PEBA") || starts("FLEX") || starts("EVA"))
        return Group::Flexible;
    if (starts("PVA") || starts("BVOH") || starts("HIPS"))
        return Group::Support;
    if (starts("PLA") || starts("PHA"))
        return Group::Pla;
    if (starts("PET") || starts("PCTG") || starts("CPE") || starts("COPE"))
        return Group::Petg;
    if (starts("ABS") || starts("ASA"))
        return Group::Abs;
    if (starts("PC") || starts("PA") || starts("PP") || starts("PE") || starts("NYLON"))
        return Group::Engineering;
    return Group::Other;
}

using Anchors = std::array<double, 8>;
constexpr Anchors anchor_sizes { 0.2, 0.25, 0.3, 0.4, 0.5, 0.6, 0.8, 1.0 };

// Medians of the per-size presets of BBL, Snapmaker, Qidi, Prusa and others, 0.4 = 1.
const Anchors &flow_anchors(Group group)
{
    static const Anchors pla { 0.12, 0.25, 0.42, 1., 1.05, 1.1, 1.15, 1.2 };
    static const Anchors petg { 0.09, 0.22, 0.4, 1., 1.05, 1.1, 1.15, 1.2 };
    static const Anchors abs { 0.14, 0.26, 0.45, 1., 1.05, 1.1, 1.15, 1.2 };
    static const Anchors engineering { 0.07, 0.18, 0.35, 1., 1.05, 1.1, 1.15, 1.2 };
    static const Anchors flexible { 0.3, 0.45, 0.6, 1., 1.05, 1.1, 1.15, 1.2 };
    static const Anchors support { 0.06, 0.15, 0.3, 1., 1.05, 1.1, 1.15, 1.2 };
    static const Anchors other { 0.1, 0.23, 0.4, 1., 1.05, 1.1, 1.15, 1.2 };
    switch (group) {
    case Group::Pla: return pla;
    case Group::Petg: return petg;
    case Group::Abs: return abs;
    case Group::Engineering: return engineering;
    case Group::Flexible: return flexible;
    case Group::Support: return support;
    default: return other;
    }
}

// Prusa's M572 values per nozzle and Snapmaker's tuned U1 presets, 0.4 = 1.
const Anchors &pressure_advance_anchors(Group group)
{
    static const Anchors pla { 7., 3.5, 2.2, 1., 0.75, 0.6, 0.42, 0.32 };
    static const Anchors petg { 6., 3.5, 2., 1., 0.8, 0.62, 0.4, 0.3 };
    static const Anchors abs { 6., 4., 2.8, 1., 0.85, 0.65, 0.48, 0.36 };
    static const Anchors engineering { 5., 3., 1.8, 1., 0.7, 0.5, 0.32, 0.24 };
    static const Anchors flexible { 3., 2.2, 1.7, 1., 0.85, 0.65, 0.52, 0.42 };
    static const Anchors support { 6., 3.5, 2.2, 1., 0.8, 0.65, 0.5, 0.38 };
    static const Anchors other { 6., 3.5, 2.2, 1., 0.78, 0.6, 0.42, 0.32 };
    switch (group) {
    case Group::Pla: return pla;
    case Group::Petg: return petg;
    case Group::Abs: return abs;
    case Group::Engineering: return engineering;
    case Group::Flexible: return flexible;
    case Group::Support: return support;
    default: return other;
    }
}

// mm3/s at 0.2 mm, the caps vendors set there.
double ceiling_at_02(Group group)
{
    switch (group) {
    case Group::Pla: return 2.;
    case Group::Petg: return 1.5;
    case Group::Abs: return 2.;
    case Group::Engineering: return 1.2;
    case Group::Flexible: return 1.6;
    case Group::Support: return 0.6;
    default: return 1.5;
    }
}

// Log-log interpolation between the anchors; the edge segments extend beyond them.
double interpolate(const Anchors &values, double size)
{
    if (size <= 0.)
        return 1.;
    size_t i = 1;
    while (i + 1 < anchor_sizes.size() && size > anchor_sizes[i])
        ++i;
    const double x0 = std::log(anchor_sizes[i - 1]), x1 = std::log(anchor_sizes[i]);
    const double y0 = std::log(values[i - 1]), y1 = std::log(values[i]);
    return std::exp(y0 + (y1 - y0) * (std::log(size) - x0) / (x1 - x0));
}

bool same_size(double a, double b) { return std::abs(a - b) < EPSILON; }

double rounded(double value, double step) { return std::round(value / step) * step; }

// printer_variant as a number, else the first nozzle diameter.
double machine_size(const Preset &machine)
{
    if (const double home = home_nozzle_size(machine.config); home > 0.)
        return home;
    const auto *diameters = machine.config.option<ConfigOptionFloats>("nozzle_diameter");
    return diameters != nullptr && !diameters->values.empty() ? diameters->values.front() : 0.;
}

std::string printer_model(const Preset &machine)
{
    const auto *opt = machine.config.option<ConfigOptionString>("printer_model");
    return opt != nullptr ? opt->value : std::string();
}

// The listed printer size nearest to `nozzle_size`, the model of `machine` first; 0 when none resolves.
double listed_size(const PresetBundle &bundle, const Preset &filament, const Preset &machine, double nozzle_size)
{
    const auto *list = filament.config.option<ConfigOptionStrings>("compatible_printers");
    if (list == nullptr)
        return 0.;
    const std::string model = printer_model(machine);
    auto nearer = [nozzle_size](double size, double best) {
        return best <= 0. || std::abs(std::log(size / nozzle_size)) < std::abs(std::log(best / nozzle_size)) - EPSILON;
    };
    double same_model = 0., any = 0.;
    for (const std::string &name : list->values) {
        const Preset *listed = bundle.printers.find_preset(name, false);
        const double  size   = listed != nullptr ? machine_size(*listed) : 0.;
        if (size <= 0.)
            continue;
        if (nearer(size, any))
            any = size;
        if (!model.empty() && printer_model(*listed) == model && nearer(size, same_model))
            same_model = size;
    }
    return same_model > 0. ? same_model : any;
}

// The system ancestor with its saved values; get_preset_parent() hands out the edited copy.
const Preset *saved_system_ancestor(const PresetBundle &bundle, const Preset &filament)
{
    const PresetCollection &filaments = bundle.filaments;
    const Preset *ancestor = system_ancestor(filaments, &filament == &filaments.get_edited_preset() ? filaments.get_selected_preset() : filament);
    return ancestor == &filaments.get_edited_preset() ? &filaments.get_selected_preset() : ancestor;
}

// The values scale_filament_config() reads.
DynamicPrintConfig scaled_values(const DynamicPrintConfig &filament)
{
    DynamicPrintConfig out;
    std::set<std::string> keys = scaled_keys();
    keys.insert({ "filament_type", "filament_soluble" });
    for (const std::string &key : keys)
        if (const ConfigOption *opt = filament.option(key); opt != nullptr)
            out.set_key_value(key, opt->clone());
    return out;
}

bool first_bool(const DynamicPrintConfig &config, const std::string &key)
{
    const auto *opt = dynamic_cast<const ConfigOptionVector<unsigned char> *>(config.option(key));
    return opt != nullptr && !opt->values.empty() && opt->values.front() != 0;
}

const std::set<std::string> &flow_keys()
{
    static const std::set<std::string> keys = { "filament_max_volumetric_speed", "filament_max_external_volumetric_speed",
                                                "filament_flush_volumetric_speed", "filament_ramming_volumetric_speed",
                                                "filament_ramming_volumetric_speed_nc", "filament_multitool_ramming_flow" };
    return keys;
}

} // namespace

const Preset &extruder_machine(const PresetBundle &bundle, const State &heads, size_t head, double size)
{
    if (head < heads.head_machine.size() && heads.head_machine[head] != nullptr)
        return *heads.head_machine[head];
    const Preset     &printer = bundle.printers.get_edited_preset();
    const std::string model   = printer_model(printer);
    if (!model.empty() && !same_size(machine_size(printer), size))
        if (const Preset *machine = head_machine_preset(bundle.printers, model, size); machine != nullptr)
            return *machine;
    return printer;
}

double flow_factor(const std::string &filament_type, bool support, double nozzle_size)
{
    // Larger nozzles are melt-limited: no gain past 1 mm.
    return interpolate(flow_anchors(group_of(filament_type, support)), std::min(nozzle_size, anchor_sizes.back()));
}

double pressure_advance_factor(const std::string &filament_type, bool support, double nozzle_size)
{
    return interpolate(pressure_advance_anchors(group_of(filament_type, support)), nozzle_size);
}

double flow_ceiling(const std::string &filament_type, bool support, double nozzle_size)
{
    if (nozzle_size <= 0. || nozzle_size >= reference_nozzle_size - EPSILON)
        return 0.;
    return ceiling_at_02(group_of(filament_type, support)) * std::pow(nozzle_size / 0.2, 3.);
}

const std::set<std::string> &scaled_keys()
{
    static const std::set<std::string> keys = [] {
        std::set<std::string> out = flow_keys();
        out.insert("pressure_advance");
        return out;
    }();
    return keys;
}

double scaling_source_size(const PresetBundle &bundle, const Preset &filament, const Preset &machine, double nozzle_size)
{
    if (nozzle_size <= 0. || filament.is_default)
        return 0.;
    // Saving pins a user preset to the printer of the moment; its values are those of the ancestor.
    const Preset *ancestor = saved_system_ancestor(bundle, filament);
    const Preset &rated    = ancestor != nullptr ? *ancestor : filament;
    double        from     = reference_nozzle_size;
    if (restricts_printers(rated)) {
        from = listed_size(bundle, rated, machine, nozzle_size);
        if (from <= 0.) {
            // Restricted by a condition: made for the machine preset it accepts.
            const bool compatible = is_compatible_with_printer(bundle.filaments.get_preset_with_vendor_profile(rated),
                                                               bundle.printers.get_preset_with_vendor_profile(machine));
            from = machine_size(compatible ? machine : bundle.printers.get_edited_preset());
        }
        if (from <= 0.)
            from = reference_nozzle_size;
    }
    return same_size(from, nozzle_size) ? 0. : from;
}

KeptColumns user_set_columns(const PresetBundle &bundle, const Preset &filament)
{
    KeptColumns                    out;
    const Preset                  *ancestor = saved_system_ancestor(bundle, filament);
    const std::vector<std::string> variants = filament_variants(filament.config);
    const std::vector<std::string> bases    = ancestor != nullptr ? filament_variants(ancestor->config) : std::vector<std::string>();
    for (const std::string &key : scaled_keys()) {
        const auto *mine = dynamic_cast<const ConfigOptionVectorBase *>(filament.config.option(key));
        if (mine == nullptr)
            continue;
        const auto                    *base   = ancestor != nullptr ? dynamic_cast<const ConfigOptionVectorBase *>(ancestor->config.option(key)) : nullptr;
        const std::vector<std::string> values = mine->vserialize();
        const std::vector<std::string> theirs = base != nullptr ? base->vserialize() : std::vector<std::string>();
        for (size_t column = 0; column < values.size(); ++column) {
            // Columns pair by variant name; one the ancestor lacks compares with its column 0.
            size_t at = column;
            if (column < variants.size() && !bases.empty()) {
                const auto it = std::find(bases.begin(), bases.end(), variants[column]);
                at            = it != bases.end() ? size_t(it - bases.begin()) : 0;
            }
            if (at >= theirs.size() || values[column] != theirs[at])
                out[key].insert(column);
        }
    }
    return out;
}

const Preset *size_version(const PresetBundle &bundle, const Preset &filament, const Preset &machine, double nozzle_size)
{
    if (nozzle_size <= 0.)
        return nullptr;
    const Preset *ancestor = saved_system_ancestor(bundle, filament);
    const Preset *version  = ancestor != nullptr ? version_for(bundle.filaments, *ancestor, machine) : nullptr;
    // As the filament follow rule takes it, and made for that size.
    if (version == nullptr || !fits(bundle, *version, machine) || scaling_source_size(bundle, *version, machine, nozzle_size) > 0.)
        return nullptr;
    return version;
}

bool filled_filament(const std::string &filament_type, const std::string &name)
{
    static const std::array<const char *, 3> marks { "CF", "GF", "WOOD" };
    const std::string type = boost::algorithm::to_upper_copy(filament_type);
    for (const char *mark : marks)
        if (type.find(mark) != std::string::npos)
            return true;
    // "R": recycled ("PETG-rCF").
    static const std::set<std::string> polymers { "R", "PA", "PAHT", "PPA", "PPS", "PP", "PCTG", "PC", "PE", "PET", "PETG", "PLA", "ABS", "ASA", "TPU" };
    const std::string words  = boost::algorithm::to_upper_copy(name.substr(0, name.find('@')));
    auto              letter = [](char c) { return c >= 'A' && c <= 'Z'; };
    for (size_t at = 0; at < words.size();) {
        if (!letter(words[at])) {
            ++at;
            continue;
        }
        size_t end = at;
        while (end < words.size() && letter(words[end]))
            ++end;
        const std::string run = words.substr(at, end - at);
        at                    = end;
        if (std::find(marks.begin(), marks.end(), run) != marks.end())
            return true;
        if (run.size() > 2 && (boost::algorithm::ends_with(run, "CF") || boost::algorithm::ends_with(run, "GF")) &&
            polymers.count(run.substr(0, run.size() - 2)) != 0)
            return true;
    }
    return false;
}

bool scale_filament_config(DynamicPrintConfig &filament, double from, double to, const KeptColumns &kept)
{
    if (from <= 0. || to <= 0. || same_size(from, to))
        return false;
    const auto       *types   = filament.option<ConfigOptionStrings>("filament_type");
    const std::string type    = types != nullptr && !types->values.empty() ? types->values.front() : std::string();
    const bool        support = first_bool(filament, "filament_soluble");

    const double flow_ratio = flow_factor(type, support, to) / flow_factor(type, support, from);
    const double ceiling    = flow_ceiling(type, support, to);
    const double pa_ratio   = pressure_advance_factor(type, support, to) / pressure_advance_factor(type, support, from);

    bool changed = false;
    for (const std::string &key : scaled_keys()) {
        auto *opt = dynamic_cast<ConfigOptionVector<double> *>(filament.option(key));
        if (opt == nullptr)
            continue;
        const auto kept_columns     = kept.find(key);
        const bool pressure_advance = key == "pressure_advance";
        for (size_t column = 0; column < opt->values.size(); ++column) {
            if (kept_columns != kept.end() && kept_columns->second.count(column) != 0)
                continue;
            double &value = opt->values[column];
            // nil, 0 ("no limit") and -1 ("use the max volumetric speed") stay.
            if (std::isnan(value) || value <= 0.)
                continue;
            const double old = value;
            if (pressure_advance)
                value = rounded(value * pa_ratio, 0.0001);
            else {
                double scaled = value * flow_ratio;
                if (ceiling > 0.)
                    scaled = std::min(scaled, ceiling);
                // A larger nozzle never flows less than the preset's own size.
                if (to > from)
                    scaled = std::max(scaled, value);
                value = std::max(rounded(scaled, 0.01), 0.01);
            }
            changed |= value != old;
        }
    }
    return changed;
}

SlotScaling slot_scaling(const PresetBundle &bundle, const State &heads, const Preset &filament, size_t head, double nozzle_size)
{
    SlotScaling out;
    out.to = nozzle_size;
    const Preset &machine    = extruder_machine(bundle, heads, head, nozzle_size);
    auto          first_type = [](const Preset &preset) {
        const auto *types = preset.config.option<ConfigOptionStrings>("filament_type");
        return types != nullptr && !types->values.empty() ? types->values.front() : std::string();
    };
    const std::string type     = first_type(filament);
    const Preset     *ancestor = saved_system_ancestor(bundle, filament);
    // A maker's fiber or wood profile made for exactly this size is exempt.
    const bool maker_made = ancestor != nullptr && filled_filament(first_type(*ancestor), ancestor->name) &&
                            same_size(preset_nozzle_size(bundle, *ancestor), nozzle_size);
    out.filled = nozzle_size < reference_nozzle_size - EPSILON &&
                 (filled_filament(type, filament.name) || (ancestor != nullptr && filled_filament(type, ancestor->name))) && !maker_made;

    const double from = scaling_source_size(bundle, filament, machine, nozzle_size);
    if (from <= 0.)
        return out;
    const double pinned = preset_nozzle_size(bundle, filament);
    out.made_for        = restricts_printers(ancestor != nullptr ? *ancestor : filament) ? (pinned > 0. ? pinned : from) : 0.;
    out.version         = size_version(bundle, filament, machine, nozzle_size) != nullptr;
    out.kept            = user_set_columns(bundle, filament);
    DynamicPrintConfig values  = scaled_values(filament.config);
    const bool         changes = scale_filament_config(values, from, nozzle_size, out.kept);
    const bool         follow  = bundle.nozzle_filament_enabled && heads.rule_on;
    // Where presets follow the nozzle size, a user preset is the user's own only on extruders it fits.
    const bool own = !filament.is_system && !filament.is_default && (!follow || fits(bundle, filament, machine));
    out.unadapted = out.made_for > 0. && !same_size(out.made_for, nozzle_size) && changes && !own;
    out.from      = !out.version && changes ? from : 0.;
    return out;
}

std::vector<SlotScaling> slot_scalings(const PresetBundle &bundle, const DynamicPrintConfig &full, const std::vector<const Preset *> &slot_presets,
                                       const std::vector<int> &filament_maps, std::optional<FilamentMapMode> map_mode)
{
    std::vector<SlotScaling> out(slot_presets.size());
    const auto *diameters = full.option<ConfigOptionFloats>("nozzle_diameter");
    if (diameters == nullptr || diameters->values.empty())
        return out;
    const std::vector<double> &sizes    = diameters->values;
    const bool                 one_size = std::all_of(sizes.begin(), sizes.end(), [&sizes](double size) { return same_size(size, sizes.front()); });

    std::vector<size_t> heads(slot_presets.size(), 0);
    if (!one_size) {
        if (!map_mode)
            if (const auto *opt = full.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode"); opt != nullptr)
                map_mode = opt->value;
        const bool binding = map_mode && !is_auto_filament_map_mode(*map_mode);
        // Grouped while slicing: the extruder of a filament is not known yet.
        if (!binding && const_cast<PresetBundle &>(bundle).is_bbl_vendor())
            return out;
        const auto  *master_opt = full.option<ConfigOptionInt>("master_extruder_id");
        const size_t master     = master_opt != nullptr && master_opt->value >= 1 ? size_t(master_opt->value - 1) : 0;
        heads = filament_heads(slot_presets.size(), sizes.size(), filament_maps, binding, master);
    }

    const State   heads_state = head_state(bundle);
    const bool    follow      = bundle.nozzle_filament_enabled && heads_state.rule_on;
    const Preset &printer     = bundle.printers.get_edited_preset();
    for (size_t slot = 0; slot < slot_presets.size(); ++slot) {
        const Preset *preset = slot_presets[slot];
        const size_t  head   = heads[slot];
        if (preset == nullptr || head >= sizes.size() || bundle.is_mixed_filament(slot))
            continue;
        out[slot] = slot_scaling(bundle, heads_state, *preset, head, sizes[head]);
        // Printed by another extruder than the follow rule assigns: left to the plate map notice.
        if (const Preset *assigned = heads_state.machine_of(slot);
            follow && &extruder_machine(bundle, heads_state, head, sizes[head]) != (assigned != nullptr ? assigned : &printer))
            out[slot].unadapted = false;
        if (out[slot].from <= 0. || !bundle.filament_nozzle_scaling)
            continue;
        size_t kept = 0;
        for (const auto &[key, columns] : out[slot].kept)
            kept += columns.size();
        BOOST_LOG_TRIVIAL(debug) << "NozzleFilament: filament " << slot + 1 << " \"" << preset->name << "\" scaled from " << out[slot].from << " to "
                                 << sizes[head] << " mm, " << kept << " value(s) set by the user kept";
    }
    return out;
}

}} // namespace Slic3r::NozzleFilament
