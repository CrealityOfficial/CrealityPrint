#include <wx/wx.h>
#include <wx/dataview.h>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

class ConfigRelateEncodingTestApp : public wxApp {
public:
    bool OnInit() override { return true; }
};
wxIMPLEMENT_APP_NO_MAIN(ConfigRelateEncodingTestApp);

static void require(bool condition, const std::string& message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

static wxString test_from_u8(const std::string& str)
{
    return wxString::FromUTF8(str.c_str());
}

static std::string test_into_u8(const wxString& str)
{
    auto buffer_utf8 = str.utf8_str();
    return std::string(buffer_utf8.data());
}

int main(int argc, char** argv)
{
    if (!wxEntryStart(argc, argv))
        return 1;
    wxTheApp->CallOnInit();
    wxTheApp->SetExitOnFrameDelete(false);

    // Exact custom printer model names from ZenTao Bug #18486 plus special-character / multi-script cases.
    const std::vector<std::string> utf8_models = {
        "Creality K2 Plus",
        "cp create k2 create",
        "~!#$%^&()_+'-=[]{};,. 2",
        "~! #\xEF\xBF\xA5%......& \xEF\xBC\x88\xEF\xBC\x89\xE2\x80\x94\xE2\x80\x94+\xE3\x80\x82 1",
        "~! #\xEF\xBF\xA5%......& \xEF\xBC\x88\xEF\xBC\x89\xE2\x80\x94\xE2\x80\x94+\xE3\x80\x82 2",
        "\xE5\x88\x9B\xE5\xBB\xBA\xE4\xB9\x88\xE5\x88\x9B\xE5\xBB\xBA\xE4\xB9\x88\xE5\x88\x9B\xE5\xBB\xBA\xE4\xB9\x88\xE5\x88\x9B\xE5\xBB\xBA\xE4\xB9\x88",
        "\xE5\x98\x8E\xE5\x98\x8E \xE4\xBA\x8E",
        "\xE7\x89\xA9\xE8\xAF\xAD\xE7\x89\xA9\xE8\xAF\xAD\xE7\x89\xA9\xE8\xAF\xAD\xE7\x89\xA9\xE8\xAF\xAD \xE7\x89\xA9\xE8\xAF\xAD",
        "Custom \\ \"Quoted\" Model",
        "Ti\xE1\xBA\xBFng Vi\xE1\xBB\x87t \xE3\x83\x97\xE3\x83\xAA\xE3\x83\xB3\xE3\x82\xBF"
    };

#ifdef _WIN32
    // On Chinese Windows (CP936/GBK), confirm the old implicit local-codepage conversion fails on Bug #18486 inputs.
    if (GetACP() == 936) {
        const wxString broken_empty_1(utf8_models[3].c_str());
        const wxString broken_empty_2(utf8_models[6].c_str());
        const wxString broken_mojibake_1(utf8_models[5].c_str());
        const wxString broken_mojibake_2(utf8_models[7].c_str());
        require(broken_empty_1.empty(), "expected CP936 implicit conversion to fail on full-width symbol model name");
        require(broken_empty_2.empty(), "expected CP936 implicit conversion to fail on odd-byte UTF-8 model name");
        require(test_into_u8(broken_mojibake_1) != utf8_models[5],
                "expected CP936 implicit conversion to corrupt Chinese model name");
        require(test_into_u8(broken_mojibake_2) != utf8_models[7],
                "expected CP936 implicit conversion to corrupt repeated Chinese model name");
    }
#endif

    auto* frame = new wxFrame(nullptr, wxID_ANY, test_from_u8(utf8_models[7]));
    require(test_into_u8(frame->GetTitle()) == utf8_models[7], "dialog/frame title UTF-8 round-trip failed");

    // 1. Verify ComboBox/Choice dropdown items and selection readback.
    auto* choice = new wxChoice(frame, wxID_ANY);
    choice->Append(wxT("all"));
    for (const std::string& model : utf8_models) {
        const wxString wx_model = test_from_u8(model);
        require(!wx_model.empty(), "from_u8 produced empty wxString for non-empty model");
        choice->Append(wx_model);
    }

    require(choice->GetCount() == utf8_models.size() + 1, "unexpected choice item count");
    for (size_t i = 0; i < utf8_models.size(); ++i) {
        choice->SetSelection(static_cast<int>(i + 1));
        const wxString label = choice->GetStringSelection();
        require(!label.empty(), "choice selection label unexpectedly empty");
        require(test_into_u8(label) == utf8_models[i],
                "choice UTF-8 round-trip mismatch at index " + std::to_string(i));
    }

    // 2. Verify wxDataViewTreeStore container/item labels (left preset tree).
    wxDataViewTreeStore store;
    for (size_t i = 0; i < utf8_models.size(); ++i) {
        const wxDataViewItem root = store.AppendContainer(wxDataViewItem(nullptr), test_from_u8(utf8_models[i]));
        const std::string preset_name = utf8_models[i] + " 0.4 nozzle";
        const wxDataViewItem leaf = store.AppendItem(root, test_from_u8(preset_name));
        require(test_into_u8(store.GetItemText(root)) == utf8_models[i],
                "tree container UTF-8 round-trip mismatch at index " + std::to_string(i));
        require(test_into_u8(store.GetItemText(leaf)) == preset_name,
                "tree item UTF-8 round-trip mismatch at index " + std::to_string(i));
    }

    // 3. Verify wxCheckBox labels (sub-dialog checklist items).
    for (size_t i = 0; i < utf8_models.size(); ++i) {
        auto* cb = new wxCheckBox(frame, wxID_ANY, test_from_u8(utf8_models[i]));
        require(test_into_u8(cb->GetLabel()) == utf8_models[i],
                "checkbox label UTF-8 round-trip mismatch at index " + std::to_string(i));
    }

    delete frame;
    wxTheApp->OnExit();
    wxEntryCleanup();
    std::cout << "config relate encoding tests passed\n";
    return 0;
}
