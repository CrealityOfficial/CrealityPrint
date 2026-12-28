#ifndef slic3r_Check3mfVendor_hpp_
#define slic3r_Check3mfVendor_hpp_

#include <string>
#include "Widgets/StyledDialog.hpp"
#include "Widgets/ComboBox.hpp"
#include "GUI_Preview.hpp"
#include "Plater.hpp"

namespace Slic3r {
class PresetBundle;
namespace GUI {

class ChoosePresetDlg;

class Check3mfVendor
{
public:
    static Check3mfVendor* getInstance();
    void updateCurPrinterType();
    // Return true for Creality 3MF file, false for other vendors
    bool check(const std::string& fileName, const std::string& printerSettingId, BusyCursor* busy, bool prompt_for_printer);
    bool get3mfConfig(const DynamicPrintConfig& config_loaded, DynamicPrintConfig& new_config_loaded);
    std::unique_ptr<PresetBundle> prepare_foreign_nozzle_project(const DynamicPrintConfig &source, const PlateDataPtrs &plates,
        Model &model, const ConfigSubstitutionContext &substitutions, wxString &notice);
    bool doSelectPrinterPreset();
    bool isCreality3mf();
    void updatePlateObject(const PlateDataPtrs& plate_data, const Slic3r::Model& model,
                           const DynamicPrintConfig& source_config);
    void centerModelToPlate(View3D* view3D, Sidebar* sidebar);

private:
    Check3mfVendor();

private:
    bool m_isCurPrinterProject = false;
    bool m_isCreality3mf = false;
    bool m_bNeedSelectPrinterPreset = false;
    std::string m_printerPresetName = "";
    int m_printerPresetIdx = -1;
    DynamicPrintConfig m_new_config_loaded;
    DynamicPrintConfig m_process_config;
    std::string m_defaultProcess;
    std::vector<vector<int>> m_vtPlateObject;
};

class ChoosePresetDlg : public StyledDialog
{
public:
    ChoosePresetDlg(wxWindow* parent, const std::string& printerSettingId, bool isCurPrinterProject, bool mismatch = false);
    static inline thread_local std::string test_project_printer;
    static bool confirm_project_printer(wxWindow* parent, const DynamicPrintConfig& config, const std::string& previous_model,
                                         BusyCursor& busy, std::string& alternate);
    std::string m_printerPresetName = "";
    int m_printerPresetIdx = -1;

protected:
    void on_dpi_changed(const wxRect& suggested_rect)override;
    void OnComboboxSelected(wxCommandEvent& evt);

private:
    wxStaticText* m_tip = nullptr;
    wxString m_message;
    ::ComboBox* m_combo = nullptr;
    std::vector<std::string> m_comboPresetNames;
    int m_comboLastSelected = -1;
};

}
}

#endif
