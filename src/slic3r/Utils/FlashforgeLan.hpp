#ifndef slic3r_FlashforgeLan_hpp_
#define slic3r_FlashforgeLan_hpp_

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "Flashforge.hpp"

// Status and control of FlashForge printers over their local HTTP API (port 8898). The printer must
// be in LAN mode. Everything here except post() is free of I/O.
namespace Slic3r { namespace FlashforgeLan {

struct Printer
{
    std::string name;
    std::string host;          // address without scheme or port
    std::string serial_number;
    std::string check_code;    // shown on the printer's screen

    bool complete() const { return !host.empty() && !serial_number.empty() && !check_code.empty(); }
};

// The printer's product id, as reported in `pid`.
enum class Model { Unknown = 0, Adventurer5M = 35, Adventurer5MPro = 36, AD5X = 38, Creator5 = 40, Creator5Pro = 41 };

// What a model's firmware acts on. It answers "Success" to commands it ignores, so a control must
// not be offered on the strength of a reply.
struct Capabilities
{
    int  max_nozzle_temp{280};
    int  max_bed_temp{110};
    int  max_chamber_temp{0};      // 0: no chamber heater
    bool nozzle_array{false};      // four tools, set through `nozzles` only
    bool chamber_fan{false};
    int  fan_scale{100};           // value of a fan at full speed
    bool filtration{false};
    bool motion{false};            // homing, moving and extruding
    bool slot_config{false};       // material name and colour of a slot
    bool slot_feed{false};         // loading and unloading a slot
    bool clear_error{false};
};
Capabilities capabilities(Model model);

struct Heater
{
    double current{0};
    double target{0};
};

struct Status
{
    Model       model{Model::Unknown};
    std::string name, model_name, firmware, state, error_code;
    std::vector<Heater> nozzles;
    Heater      bed;
    std::optional<Heater> chamber;     // empty without a chamber sensor
    std::string job_name;
    double      progress{0};           // 0..1
    int         layer{0}, layer_count{0};
    int         elapsed_s{0}, remaining_s{0};
    int         speed_percent{100};
    double      z_offset{0};
    int         cooling_fan{0}, chamber_fan{0};
    std::optional<bool> light, door_open, internal_fan, external_fan;
    std::string camera_url;
    bool        has_material_station{false};
    int         current_slot{0};       // 1-based, 0: none
    bool        station_busy{false};
    std::vector<FlashforgeMaterialSlot> slots;

    // A job is on the printer, running or paused.
    bool job_active() const;
    bool can_pause() const;
    bool can_resume() const;
    // The last job ended and the printer waits for the plate to be emptied.
    bool needs_plate_clearing() const;
    // Nothing is running, so the axes may be moved and a print started.
    bool idle() const;
    // Not working on a job. Some time after a start command this means that the print did not begin.
    bool waiting() const;
};

struct FileTool
{
    int         tool_id{0};            // 0-based
    std::string material_name, material_color;
    int         slot_id{0};            // 1-based slot the file was sent for, 0: not reported
};

struct File
{
    std::string name;
    int         printing_time_s{0};    // 0: not reported
    double      filament_g{0};
    bool        use_material_station{false};
    std::vector<FileTool> tools;
};

// Assignment of a file's tool to a slot of the material station.
struct Mapping
{
    FileTool               tool;
    FlashforgeMaterialSlot slot;
};

// False when the reply is not JSON or reports a failure; `error` then describes it, translated.
bool check_reply(const std::string& body, std::string& error);
bool parse_status(const std::string& body, Status& status, std::string& error);
bool parse_files(const std::string& body, std::vector<File>& files, std::string& error);

// The printer answers "Success" to a start command whether or not it then prints. How long to watch
// its status for a start, and what to tell the user, translated, when there was none.
constexpr int START_TIMEOUT_S = 60;
std::string   not_started(const Status& status);

// Request bodies. Values are limited to what the model accepts, and only the named value is changed.
std::string credentials(const Printer& printer);
std::string set_nozzle(const Printer& printer, Model model, size_t tool, int celsius);
std::string set_bed(const Printer& printer, Model model, int celsius);
std::string set_chamber(const Printer& printer, Model model, int celsius);
std::string set_speed(const Printer& printer, int percent);
std::string set_z_offset(const Printer& printer, double mm);
std::string set_cooling_fan(const Printer& printer, Model model, int percent);
std::string set_chamber_fan(const Printer& printer, Model model, int percent);
std::string set_filtration(const Printer& printer, bool internal, bool external);
std::string set_light(const Printer& printer, bool on);
enum class JobAction { Pause, Resume, Cancel };
std::string job(const Printer& printer, JobAction action);
std::string clear_platform(const Printer& printer);
std::string clear_error(const Printer& printer, const std::string& error_code);
std::string home(const Printer& printer);
std::string move(const Printer& printer, char axis, double mm);
std::string extrude(const Printer& printer, double mm);
std::string set_slot(const Printer& printer, int slot, const std::string& material, const std::string& color);
enum class FeedAction { Load = 0, Unload = 1, Cancel = 2 };
std::string feed_slot(const Printer& printer, int slot, FeedAction action);
std::string print_file(const Printer& printer, const std::string& file, bool level, const std::vector<Mapping>& mappings);

// Materials and colours the printers' own screens know. The Creator 5 turns other colours white.
const std::vector<std::string>& slot_materials();
const std::vector<std::string>& slot_colors(Model model);

// The saved printers' text form, one per serial number.
std::string to_text(const Printer& printer);
bool        from_text(const std::string& serial_number, const std::string& text, Printer& printer);

// Address without scheme, port or path.
std::string host_only(const std::string& address);
// `url` when it is a plain http stream on the printer itself, otherwise empty.
std::string camera_stream(const Printer& printer, const std::string& url);

// Posts to `path` ("detail", "control", "gcodeList", "printGcode") in the background. `done` runs on
// a worker thread with the reply, or with a non-empty error.
void post(const Printer& printer, const std::string& path, const std::string& body,
          std::function<void(std::string reply, std::string error)> done);

}} // namespace Slic3r::FlashforgeLan

#endif
