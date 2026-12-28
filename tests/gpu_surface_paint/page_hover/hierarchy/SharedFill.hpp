#pragma once
namespace Slic3r::GUI::PageFill::cpu_sparse { struct Selection; }
namespace Slic3r::GUI::PageHoverTest::cpu_sparse {
// Fixtures add their own sources/oracles while exercising the production core.
using namespace Slic3r::GUI::PageFill::cpu_sparse;
// A direct declaration hides GUI::Selection during enclosing-namespace lookup.
using ::Slic3r::GUI::PageFill::cpu_sparse::Selection;
}
