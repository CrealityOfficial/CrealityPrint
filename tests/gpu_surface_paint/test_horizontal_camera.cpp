#include "slic3r/GUI/Camera.hpp"

#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;

namespace {
void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

void require_angle(const Camera& camera, double expected_degrees)
{
    float radians = 0.0f;
    camera.calc_horizontal_rotate_rad(radians);
    require(std::isfinite(radians), "horizontal angle must remain finite");
    const double expected = expected_degrees * M_PI / 180.0;
    require(std::abs(std::remainder(double(radians) - expected, 2.0 * M_PI)) < 1e-6,
            "horizontal angle must match the camera yaw including its sign");
}

void verify_horizontal_views()
{
    struct ViewCase {
        double degrees;
        Vec3d forward;
        Vec3d right;
    };
    const std::array<ViewCase, 5> views {{
        {0.0, Vec3d(0, 1, 0), Vec3d(1, 0, 0)},
        {90.0, Vec3d(1, 0, 0), Vec3d(0, -1, 0)},
        {-90.0, Vec3d(-1, 0, 0), Vec3d(0, 1, 0)},
        {180.0, Vec3d(0, -1, 0), Vec3d(-1, 0, 0)},
        {-180.0, Vec3d(0, -1, 0), Vec3d(-1, 0, 0)}
    }};
    const Vec3d target(31.0, 27.0, 15.0);
    for (const auto& view : views) {
        Camera camera;
        camera.set_target(target);
        camera.select_view("front");
        const double distance = camera.get_distance();
        const Vec3d projected_target = camera.get_view_matrix() * target;
        camera.rotate_local_with_target(Vec3d(0.0, view.degrees * M_PI / 180.0, 0.0), target);

        require(camera.is_looking_front(), "yaw must keep the camera horizontal");
        require(camera.get_dir_up().isApprox(Vec3d::UnitZ(), 1e-10), "world Z must remain screen up");
        require(camera.get_dir_forward().isApprox(view.forward, 1e-10), "yaw direction changed");
        require(camera.get_dir_right().isApprox(view.right, 1e-10), "camera right direction changed");
        require(camera.get_target().isApprox(target, 1e-10), "rotation must preserve the selected target");
        require(std::abs(camera.get_distance() - distance) < 1e-8, "rotation must preserve camera distance");
        require((camera.get_view_matrix() * target).isApprox(projected_target, 1e-10),
                "selected target must remain in the same screen position");
        require_angle(camera, view.degrees);
    }
}

void verify_rotation_roundtrip_and_offset_pivot()
{
    Camera camera;
    camera.select_view("front");
    const Transform3d initial = camera.get_view_matrix();
    const Vec3d pivot(60.0, 40.0, 25.0);
    const Vec3d projected_pivot = initial * pivot;
    camera.rotate_local_with_target(Vec3d(0.0, M_PI / 2.0, 0.0), pivot);
    require((camera.get_view_matrix() * pivot).isApprox(projected_pivot, 1e-10),
            "an offset selection must stay fixed while the camera rotates");
    require_angle(camera, 90.0);
    camera.rotate_local_with_target(Vec3d(0.0, -M_PI / 2.0, 0.0), pivot);
    require(camera.get_view_matrix().matrix().isApprox(initial.matrix(), 1e-10),
            "opposite horizontal rotations must recover the original camera");
    require_angle(camera, 0.0);
}

void verify_external_navigation()
{
    Camera camera;
    camera.select_view("left");
    require_angle(camera, 90.0);
    camera.select_view("right");
    require_angle(camera, -90.0);
    camera.select_view("rear");
    require_angle(camera, 180.0);

    for (const char* direction : {"top", "bottom", "iso"}) {
        camera.select_view(direction);
        require(!camera.is_looking_front(), "non-horizontal navigation must disable keep-horizontal mode");
        float radians = 0.75f;
        camera.calc_horizontal_rotate_rad(radians);
        require(radians == 0.75f, "non-horizontal views must preserve the last horizontal angle");
    }

    camera.select_view("front");
    camera.rotate_local_around_target(Vec3d(0.2, 0.0, 0.0));
    require(!camera.is_looking_front(), "mouse pitch must disable keep-horizontal mode");
}
}

int main()
{
    try {
        verify_horizontal_views();
        verify_rotation_roundtrip_and_offset_pivot();
        verify_external_navigation();
        std::cout << "PASS horizontal camera views, rotation and navigation\n";
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << exception.what() << '\n';
        return 1;
    }
}
