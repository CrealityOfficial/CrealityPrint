#ifndef slic3r_FlushVolCalc_hpp_
#define slic3r_FlushVolCalc_hpp_

#include "PresetBundle.hpp"
#include "PrintConfig.hpp"
namespace Slic3r {

extern const int g_min_flush_volume_from_support;
extern const int g_flush_volume_to_support;
extern const int g_max_flush_volume;

class FlushVolCalculator
{
public:
    FlushVolCalculator(int min, int max, float multiplier = 1.0f);
    ~FlushVolCalculator()
    {
    }

    int calc_flush_vol(unsigned char src_a, unsigned char src_r, unsigned char src_g, unsigned char src_b,
        unsigned char dst_a, unsigned char dst_r, unsigned char dst_g, unsigned char dst_b);

private:
    int m_min_flush_vol;
    int m_max_flush_vol;
    float m_multiplier;
};

// A shared material-pair table can span both diameter modes. Physical nozzle IDs
// still identify the resident material and the parameters used to calculate a column.
bool uses_shared_flush_matrix(const PresetBundle& bundle);
bool uses_shared_flush_matrix(const ConfigOptionResolver& config);

// Without a map only identical blocks may be collapsed. On failure leave the input untouched.
bool collapse_flush_matrix(std::vector<double>& matrix, size_t filaments, size_t nozzles,
                           const std::vector<int>& filament_map = {});

struct SharedFlushVolumes {
    std::vector<double> matrix;
    std::vector<int>    minimum;      // [from * F + to]
    std::vector<int>    type_minimum; // [to], negative for unresolved columns
};

SharedFlushVolumes calculate_shared_flush_volumes(const DynamicPrintConfig& config, const PresetBundle* bundle);
void update_shared_flush_volumes(PresetBundle& bundle, const DynamicPrintConfig& config, int changed_filament = -1);
void refresh_remapped_flush_volumes(PresetBundle& bundle, DynamicPrintConfig& runtime, const std::vector<int>& old_map);

void recalc_flushing_volumes(DynamicPrintConfig& config, PresetBundle& bundle);
void recalc_flushing_volumes(PresetBundle& bundle);
}

#endif
