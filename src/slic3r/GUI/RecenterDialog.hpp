#pragma once

#include "MsgDialog.hpp"

namespace Slic3r::GUI {

class RecenterDialog final : public MessageDialog
{
public:
    explicit RecenterDialog(wxWindow* parent);
};

} // namespace Slic3r::GUI
