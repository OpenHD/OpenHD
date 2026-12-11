#pragma once
#include <string>
#include <memory>
namespace openhd {
namespace ui {
    enum class DashboardAction { None, Restart, Shutdown, Configure, Exit };
    DashboardAction take_dashboard_action();
    struct DashboardStatus {
        std::string version = "OpenHD";
        // Release of the image (3.0.0-rc1); empty when not installed from one
        std::string image_release;
        std::string platform = "Unknown";
        std::string camera = "N/A";
        std::string wifi = "Unknown";
        std::string links[5] = {"Unknown", "Unknown", "Unknown", "Unknown", "Unknown"};
        bool portable_controls = false;
        std::string radio_summary, video_summary, telemetry_summary;
    };
    void set_dashboard_status(const DashboardStatus& status);
    bool ncurses_active();
    void init_ncurses();
    void shutdown_ncurses();
    void ncurses_log(const std::string& logger_name, int level, const std::string& msg);
    void update_ncurses();
}
}
