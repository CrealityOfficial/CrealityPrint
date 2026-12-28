#ifndef slic3r_GUI_Init_hpp_
#define slic3r_GUI_Init_hpp_

#include <libslic3r/Preset.hpp>
#include <libslic3r/PrintConfig.hpp>

namespace Slic3r {

namespace GUI {

struct GUI_InitParams
{
	int		                    argc;
	char	                  **argv;

	// Substitutions of unknown configuration values done during loading of user presets.
	PresetsConfigSubstitutions  preset_substitutions;

    std::vector<std::string>    load_configs;
    DynamicPrintConfig          extra_config;
    std::vector<std::string>    input_files;

    //BBS: remove start_as_gcodeviewer logic
	//bool	                    start_as_gcodeviewer;
	bool                        input_gcode { false };
};

#if defined(_WIN32) || defined(__linux__)
int run_gl_paint_prewarm(int argc, char** argv);
#endif

int GUI_Run(GUI_InitParams &params);
int GUI_Run(int argc, char **argv);

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GUI_Init_hpp_
