#include "../../src/slic3r/GUI/CxAgentEndpointPolicy.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

using namespace Slic3r::GUI;

static void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

int main()
{
    const std::string china = "https://cxagent.crealitycloud.cn";
    const std::string global = "https://cxagent.crealitycloud.com";
    const std::string dev = "https://cxagent-dev.crealitycloud.cn";

    for (const auto* channel : {"Beta", "Beta1", "Beta2", " beta "}) {
        for (const std::string& saved : {std::string(), dev, global,
                                        std::string("http://localhost:5175/")}) {
            require(cxagent_startup_api_base(channel, "China", saved).empty(),
                    "Beta must discard a saved DEV/local/wrong-region endpoint at startup");
            require(cxagent_startup_api_base(channel, "Europe", saved).empty(),
                    "Overseas Beta must defer regional selection until an AI entry is initialized");
            const std::string pending = cxagent_startup_api_base(channel, "", saved);
            require(pending.empty(), "Beta must not save an overseas endpoint before its region is known");
            require(resolve_cxagent_endpoint(channel, "China", pending).api_base == china,
                    "First-run China selection must use the domestic endpoint after startup");
            require(resolve_cxagent_endpoint(channel, "Europe", pending).api_base == global,
                    "First-run overseas selection must use the global endpoint after startup");
        }

        // A manual switch works in the current run, but cannot become the next
        // launch's default. This is the upgrade/restart regression being fixed.
        std::string saved = cxagent_startup_api_base(channel, "China", dev);
        require(resolve_cxagent_endpoint(channel, "China", saved).api_base == china,
                "Initial Beta selection must use the cleaned startup configuration");
        saved = dev;
        require(resolve_cxagent_endpoint(channel, "China", saved).api_base == dev,
                "Manual DEV selection must remain available within the current run");
        saved = cxagent_startup_api_base(channel, "China", saved);
        require(saved.empty(), "Restarting Beta must clear the manual DEV selection");
        require(resolve_cxagent_endpoint(channel, "China", saved).api_base == china,
                "Restarting Beta must resolve the domestic endpoint when the AI entry initializes");
    }

    require(cxagent_api_base_for_region(china, "Europe") == global,
            "Changing region on pre-production must follow the regional host");
    require(cxagent_api_base_for_region(dev, "Europe") == dev,
            "Changing region must preserve an explicitly selected DEV session");

    for (const auto* channel : {"Alpha", "Dev", "Release"}) {
        require(cxagent_startup_api_base(channel, "China", dev) == dev,
                "The Beta startup reset must not change other channels' saved settings");
    }
    require(resolve_cxagent_endpoint("Alpha", "Europe", china).api_base == dev,
            "Alpha's existing channel policy must remain unchanged");
    require(resolve_cxagent_endpoint("Release", "Europe", dev).api_base == global,
            "Release's existing channel policy must remain unchanged");

    std::cout << "CxAgent Beta startup/restart endpoint checks passed\n";
}
