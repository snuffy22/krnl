#include "btop_shared.hpp"
#include "btop_tools.hpp"
#include "btop_input.hpp"
#include "btop_menu.hpp"
namespace Runner {
Tools::atomic_waiting_lock active;
atomic<bool> redraw, stopping;
bool pause_output;
} // namespace Runner
namespace Menu {
atomic<bool> active;
bool redraw;
} // namespace Menu
namespace Input {
decltype(mouse_mappings) mouse_mappings;
}
namespace Global {
string clock, overlay, exit_error_msg;
atomic<bool> resized;
} // namespace Global
namespace Logger::detail {
bool is_enabled(Level level) { return level == Level::ERROR; }
void log_write(Level, std::string_view msg) { fprintf(stderr, "btop: %.*s\n", int(msg.size()), msg.data()); }
} // namespace Logger::detail
namespace Cpu {
string cpuName = "krnl", cpuHz;
bool cpu_temp_only, got_sensors, has_battery, supports_watts;
decltype(current_bat) current_bat;
decltype(container_engine) container_engine;
vector<string> available_fields{"total", "idle"};
string get_cpuHz() { return cpuHz; }
} // namespace Cpu
namespace Mem {
int disk_ios;
bool has_swap;
} // namespace Mem
namespace Proc {
detail_container detailed;
atomic<int> numpids;
} // namespace Proc
namespace Shared {
long coreCount;
}
namespace Net {
string selected_iface;
std::unordered_map<string, uint64_t> graph_max;
} // namespace Net
namespace Gpu {
vector<string> gpu_names;
vector<int> gpu_b_height_offsets;
decltype(shared_gpu_percent) shared_gpu_percent;
} // namespace Gpu
