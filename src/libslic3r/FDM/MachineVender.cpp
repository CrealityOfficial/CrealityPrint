#include "MachineVender.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <algorithm>
#include <boost/algorithm/string.hpp>

namespace creality
{
    static std::string normalized_printer_model(std::string printer_model)
    {
        std::transform(printer_model.begin(), printer_model.end(), printer_model.begin(),
                    [](unsigned char c) {return std::tolower(c);}
                    );
        boost::replace_all(printer_model, "_", " ");
        boost::replace_all(printer_model, "-", " ");
        boost::trim(printer_model);
        return printer_model;
    }
    MachineVender::MachineVender()
        : m_isBBLPrinter(false)
        , m_is_firmwaresoft_mm_printer(false)
    {

    }

    MachineVender::~MachineVender()
    {

    }

    void MachineVender::apply_config(Slic3r::DynamicPrintConfig* config)
    {
        if(config == nullptr)
            return;

        m_is_firmwaresoft_mm_printer = is_firmwaresoft_mm_printer_from_string(config->opt_string("printer_model"));
    }

    bool MachineVender::is_firmwaresoft_mm_printer()
    {
        return m_is_firmwaresoft_mm_printer;
    }

    void MachineVender::set_is_bbl_printer(bool isBBLPrinter)
    {
        m_isBBLPrinter = isBBLPrinter;
    }

    bool MachineVender::is_bbl_printer() const
    {
        return m_isBBLPrinter;
    }

    bool is_firmwaresoft_mm_printer_from_string(const std::string& printer_model)
    {
        std::string str = normalized_printer_model(printer_model);

        if(boost::contains(str, "f008") ||
            boost::contains(str, "k2 plus") ||
            boost::contains(str, "k1") ||
            boost::contains(str, "ender") ||
            boost::contains(str, "sparkx") ||
            boost::starts_with(str, "cr"))
            return true;

        return false;
    }

    bool is_creality_k3_printer_from_string(const std::string& printer_model)
    {
        return normalized_printer_model(printer_model) == "creality k3";
    }

    void upgrade_k3_default_start_gcode(const std::string& printer_model, std::string& gcode)
    {
        if (!is_creality_k3_printer_from_string(printer_model))
            return;

        // Projects embed a copy of the machine preset. Match the complete
        // shipped script before touching any temperature, tool or motion.
        static constexpr char legacy[] =
            "M140 S0\n"
            "M104 S0 \n"
            "START_PRINT EXTRUDER_TEMP=[nozzle_temperature_initial_layer] BED_TEMP=[bed_temperature_initial_layer_single]\n"
            "M104 S140\n"
            "M104 S220 T[initial_no_support_extruder]\n"
            "T[initial_no_support_extruder]\n"
            "M104 S[nozzle_temperature_initial_layer]\n"
            "M140 S[bed_temperature_initial_layer_single]\n"
            "M204 S2000\n"
            "G1 Z3 F600\n"
            "M83\n"
            "G1 Y0 F12000\n"
            "G1 X150 F20000\n"
            "G1 Z0.2 F600\n"
            "G1 X120 Y0 E15 F{filament_max_volumetric_speed[initial_extruder]/0.3*60*0.1}\n"
            "G1 X115 E.3742  F{outer_wall_volumetric_speed/(0.3*0.5)/4*60}\n"
            "G1 X110 E.3742  F{outer_wall_volumetric_speed/(0.3*0.5)*60}\n"
            "G1 X105 E.3742  F{outer_wall_volumetric_speed/(0.3*0.5)/4*60}\n"
            "G1 X100 E.3742  F{outer_wall_volumetric_speed/(0.3*0.5)*60}\n"
            "G1 X95 E.3742  F{outer_wall_volumetric_speed/(0.3*0.5)/4*60}\n"
            "G91\n"
            "G1 X-1 Z-0.3\n"
            "G1 X-4\n"
            "G92 E0";
        std::string normalized = gcode;
        boost::replace_all(normalized, "\r\n", "\n");
        while (!normalized.empty() && normalized.back() == '\n')
            normalized.pop_back();
        if (normalized != legacy)
            return;

        boost::replace_all(gcode, "M104 S220 T", "M104 S{nozzle_temperature_initial_layer[startup_prime_filament]} T");
        boost::replace_all(gcode, "[initial_no_support_extruder]", "[startup_prime_filament]");
        boost::replace_all(gcode, "[nozzle_temperature_initial_layer]", "{nozzle_temperature_initial_layer[startup_prime_filament]}");
        boost::replace_all(gcode, "filament_max_volumetric_speed[initial_extruder]", "filament_max_volumetric_speed[startup_prime_filament]");
        boost::replace_all(gcode, "outer_wall_volumetric_speed", "startup_prime_outer_wall_volumetric_speed");
    }
}
