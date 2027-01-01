#include "FlashforgeLan.hpp"

#include <algorithm>
#include <cmath>

#include <boost/algorithm/string.hpp>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include "Http.hpp"
#include "slic3r/GUI/I18N.hpp"

using json = nlohmann::json;

namespace Slic3r { namespace FlashforgeLan {

namespace {

// Heater values with a meaning of their own.
constexpr int KEEP = -200;
constexpr int OFF  = -100;

// Firmware sends numbers as numbers or strings, and leaves out what a model does not have.
double number(const json& obj, const char* key, double fallback = 0)
{
    const auto it = obj.find(key);
    if (it == obj.end())
        return fallback;
    double value = fallback;
    if (it->is_number())
        value = it->get<double>();
    else if (it->is_boolean())
        value = it->get<bool>() ? 1 : 0;
    else if (it->is_string()) {
        try {
            value = std::stod(it->get<std::string>());
        } catch (...) {
        }
    }
    return std::isfinite(value) ? value : fallback;
}

int integer(const json& obj, const char* key, int fallback = 0)
{
    return static_cast<int>(std::clamp(number(obj, key, fallback), -2e9, 2e9));
}

std::string text(const json& obj, const char* key)
{
    const auto it = obj.find(key);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::optional<bool> is_open(const json& obj, const char* key)
{
    const std::string value = text(obj, key);
    if (value == "open")
        return true;
    if (value == "close")
        return false;
    return std::nullopt;
}

// Decimal as a number, hexadecimal as a string ("0026" is 38).
Model model_of(const json& detail)
{
    int        pid = 0;
    const auto it  = detail.find("pid");
    if (it != detail.end() && it->is_number())
        pid = integer(detail, "pid");
    else if (it != detail.end() && it->is_string()) {
        try {
            pid = std::stoi(it->get<std::string>(), nullptr, 16);
        } catch (...) {
        }
    }
    switch (pid) {
    case int(Model::Adventurer5M):
    case int(Model::Adventurer5MPro):
    case int(Model::AD5X):
    case int(Model::Creator5):
    case int(Model::Creator5Pro): return Model(pid);
    default: return Model::Unknown;
    }
}

json request(const Printer& printer) { return {{"serialNumber", printer.serial_number}, {"checkCode", printer.check_code}}; }

std::string dump(const json& body) { return body.dump(-1, ' ', false, json::error_handler_t::replace); }

std::string control(const Printer& printer, const char* cmd, json args)
{
    json body       = request(printer);
    body["payload"] = {{"cmd", cmd}, {"args", std::move(args)}};
    return dump(body);
}

int heater_value(int celsius, int max) { return celsius <= 0 ? OFF : std::min(celsius, max); }

json temperatures(Model model)
{
    json args{{"platform", KEEP}, {"rightNozzle", KEEP}, {"leftNozzle", KEEP}, {"chamber", KEEP}};
    if (capabilities(model).nozzle_array)
        args["nozzles"] = json::array({KEEP, KEEP, KEEP, KEEP});
    return args;
}

const char* open_close(bool open) { return open ? "open" : "close"; }

} // namespace

Capabilities capabilities(Model model)
{
    Capabilities caps;
    switch (model) {
    case Model::Adventurer5MPro:
        caps.filtration = true;
        [[fallthrough]];
    case Model::Adventurer5M: caps.chamber_fan = true; break;
    case Model::AD5X:
        caps.max_nozzle_temp = 300;
        caps.chamber_fan     = true;
        caps.fan_scale       = 255;
        caps.motion = caps.slot_config = caps.slot_feed = caps.clear_error = true;
        break;
    case Model::Creator5Pro:
        caps.max_chamber_temp = 80;
        [[fallthrough]];
    case Model::Creator5:
        caps.max_nozzle_temp = 320;
        caps.nozzle_array    = true;
        caps.fan_scale       = 255;
        caps.slot_config     = true;
        break;
    case Model::Unknown: break;
    }
    return caps;
}

bool Status::can_pause() const { return state == "printing" || state == "heating"; }
bool Status::can_resume() const { return state == "pause" || state == "paused"; }
bool Status::job_active() const
{
    return can_pause() || can_resume() || state == "pausing" || state == "canceling" || state == "calibrate_doing";
}
bool Status::needs_plate_clearing() const { return state == "completed" || state == "cancel"; }
bool Status::idle() const { return state == "ready"; }
bool Status::waiting() const { return idle() || needs_plate_clearing() || state == "error"; }

std::string not_started(const Status& status)
{
    std::string text = (boost::format(_u8L("The printer accepted the file, but did not start to print within %1% seconds.")) % START_TIMEOUT_S).str();
    if (!status.error_code.empty())
        text += "\n\n" + _u8L("Error") + ": " + status.error_code;
    if (status.needs_plate_clearing())
        text += "\n\n" + _u8L("It still waits for the last print to be removed. Empty the plate, then press \"Plate is empty\" in the FlashForge tab.");
    return text + "\n\n" + _u8L("Look for a message on the printer's screen. The file is stored on the printer, so you can start it from the FlashForge tab.");
}

bool check_reply(const std::string& body, std::string& error)
{
    const json reply = json::parse(body, nullptr, false, true);
    if (!reply.is_object()) {
        error = _u8L("Flashforge returned an invalid JSON response.");
        return false;
    }
    const int code = integer(reply, "code", integer(reply, "err"));
    switch (code) {
    case 0: return true;
    case -2: error = _u8L("LAN mode is off. Turn it on in the printer's network settings."); return false;
    case 1: error = _u8L("The printer refused the serial number or the access code."); return false;
    // Also the answer to a new print while the message about the finished one is still open.
    case 2:
        error = _u8L("The printer is busy.") + "\n\n" +
                _u8L("If its last print is finished, empty the plate and close the message on the printer's screen, or press \"Plate is empty\" in the FlashForge tab. Then send the file again.");
        return false;
    default: break;
    }
    std::string message = text(reply, "message");
    if (message.empty())
        message = _u8L("Request failed");
    // TRN %1% is the error code returned by the printer, %2% its error message.
    error = (boost::format(_u8L("Flashforge local API error %1%: %2%")) % code % message).str();
    return false;
}

bool parse_status(const std::string& body, Status& status, std::string& error)
{
    if (!check_reply(body, error))
        return false;
    const json reply = json::parse(body, nullptr, false, true);
    const auto it    = reply.find("detail");
    if (it == reply.end() || !it->is_object()) {
        error = _u8L("Flashforge returned an invalid JSON response.");
        return false;
    }
    const json& d = *it;

    status            = {};
    status.model      = model_of(d);
    status.name       = text(d, "name");
    status.model_name = text(d, "model");
    status.firmware   = text(d, "firmwareVersion");
    status.state      = text(d, "status");
    status.error_code = text(d, "errorCode");

    const auto temps   = d.find("nozzleTemps");
    const auto targets = d.find("nozzleTargetTemps");
    if (temps != d.end() && temps->is_array() && !temps->empty()) {
        for (size_t i = 0; i < temps->size() && i < 8; ++i) {
            Heater nozzle;
            if ((*temps)[i].is_number())
                nozzle.current = (*temps)[i].get<double>();
            if (targets != d.end() && targets->is_array() && i < targets->size() && (*targets)[i].is_number())
                nozzle.target = (*targets)[i].get<double>();
            status.nozzles.push_back(nozzle);
        }
    } else
        status.nozzles.push_back({number(d, "rightTemp"), number(d, "rightTargetTemp")});
    status.bed = {number(d, "platTemp"), number(d, "platTargetTemp")};
    // -108 stands for no sensor. The Adventurer 5M family has none and reports 0.
    if (const double chamber = number(d, "chamberTemp", -108); chamber > 0)
        status.chamber = Heater{chamber, number(d, "chamberTargetTemp")};

    status.job_name      = text(d, "printFileName");
    status.progress      = std::clamp(number(d, "printProgress"), 0., 1.);
    status.layer         = integer(d, "printLayer");
    status.layer_count   = integer(d, "targetPrintLayer");
    status.elapsed_s     = std::max(0, integer(d, "printDuration"));
    status.remaining_s   = std::max(0, integer(d, "estimatedTime"));
    status.speed_percent = integer(d, "printSpeedAdjust", 100);
    status.z_offset      = number(d, "zAxisCompensation");
    status.cooling_fan   = integer(d, "coolingFanSpeed");
    status.chamber_fan   = integer(d, "chamberFanSpeed");
    status.light         = is_open(d, "lightStatus");
    status.door_open     = is_open(d, "doorStatus");
    status.internal_fan  = is_open(d, "internalFanStatus");
    status.external_fan  = is_open(d, "externalFanStatus");
    status.camera_url    = text(d, "cameraStreamUrl");

    Flashforge::parse_material_slots(body, status.slots, &status.has_material_station);
    if (const auto station = d.find("matlStationInfo"); station != d.end() && station->is_object()) {
        status.current_slot = integer(*station, "currentSlot");
        const int step      = integer(*station, "stateStep");
        status.station_busy = integer(*station, "stateAction") != 0 && step != 0 && step != 6;
    }
    return true;
}

bool parse_files(const std::string& body, std::vector<File>& files, std::string& error)
{
    files.clear();
    if (!check_reply(body, error))
        return false;
    const json reply = json::parse(body, nullptr, false, true);
    if (const auto it = reply.find("gcodeListDetail"); it != reply.end() && it->is_array()) {
        for (const json& entry : *it) {
            if (!entry.is_object())
                continue;
            File file;
            file.name = text(entry, "gcodeFileName");
            if (file.name.empty())
                continue;
            file.printing_time_s      = std::max(0, integer(entry, "printingTime"));
            file.filament_g           = number(entry, "totalFilamentWeight");
            file.use_material_station = number(entry, "useMatlStation") != 0;
            if (const auto tools = entry.find("gcodeToolDatas"); tools != entry.end() && tools->is_array())
                for (const json& tool : *tools)
                    if (tool.is_object())
                        file.tools.push_back({integer(tool, "toolId"), text(tool, "materialName"), text(tool, "materialColor"), integer(tool, "slotId")});
            files.push_back(std::move(file));
        }
    }
    if (files.empty())
        if (const auto it = reply.find("gcodeList"); it != reply.end() && it->is_array())
            for (const json& name : *it)
                if (name.is_string() && !name.get_ref<const std::string&>().empty()) {
                    File file;
                    file.name = name.get<std::string>();
                    files.push_back(std::move(file));
                }
    return true;
}

std::string credentials(const Printer& printer) { return dump(request(printer)); }

std::string set_nozzle(const Printer& printer, Model model, size_t tool, int celsius)
{
    const Capabilities caps = capabilities(model);
    json               args = temperatures(model);
    if (caps.nozzle_array) {
        // Here any negative value keeps the temperature, so off is 0.
        if (tool < args["nozzles"].size())
            args["nozzles"][tool] = std::clamp(celsius, 0, caps.max_nozzle_temp);
    } else if (tool == 0)
        args["rightNozzle"] = heater_value(celsius, caps.max_nozzle_temp);
    return control(printer, "temperatureCtl_cmd", std::move(args));
}

std::string set_bed(const Printer& printer, Model model, int celsius)
{
    json args        = temperatures(model);
    args["platform"] = heater_value(celsius, capabilities(model).max_bed_temp);
    return control(printer, "temperatureCtl_cmd", std::move(args));
}

std::string set_chamber(const Printer& printer, Model model, int celsius)
{
    json args = temperatures(model);
    if (const int max = capabilities(model).max_chamber_temp; max > 0)
        args["chamber"] = heater_value(celsius, max);
    return control(printer, "temperatureCtl_cmd", std::move(args));
}

// Fields left out of printerCtl_cmd keep their value.
std::string set_speed(const Printer& printer, int percent)
{
    return control(printer, "printerCtl_cmd", {{"speed", std::clamp(percent, 50, 150)}});
}

std::string set_z_offset(const Printer& printer, double mm)
{
    // Rounded to the 0.001 mm the printers show, so repeated steps do not drift.
    return control(printer, "printerCtl_cmd", {{"zAxisCompensation", std::round(std::clamp(mm, -1., 1.) * 1000) / 1000}});
}

std::string set_cooling_fan(const Printer& printer, Model model, int percent)
{
    return control(printer, "printerCtl_cmd", {{"coolingFan", std::clamp(percent, 0, 100) * capabilities(model).fan_scale / 100}});
}

std::string set_chamber_fan(const Printer& printer, Model model, int percent)
{
    return control(printer, "printerCtl_cmd", {{"chamberFan", std::clamp(percent, 0, 100) * capabilities(model).fan_scale / 100}});
}

std::string set_filtration(const Printer& printer, bool internal, bool external)
{
    return control(printer, "circulateCtl_cmd", {{"internal", open_close(internal)}, {"external", open_close(external)}});
}

std::string set_light(const Printer& printer, bool on) { return control(printer, "lightControl_cmd", {{"status", open_close(on)}}); }

std::string job(const Printer& printer, JobAction action)
{
    const char* name = action == JobAction::Pause ? "pause" : action == JobAction::Resume ? "continue" : "cancel";
    return control(printer, "jobCtl_cmd", {{"jobID", ""}, {"action", name}});
}

std::string clear_platform(const Printer& printer) { return control(printer, "stateCtrl_cmd", {{"action", "setClearPlatform"}}); }

std::string clear_error(const Printer& printer, const std::string& error_code)
{
    return control(printer, "errorCodeCtrl_cmd", {{"action", "clearErrorCode"}, {"errorCode", error_code}});
}

std::string home(const Printer& printer) { return control(printer, "homingCtrl_cmd", json::object()); }

std::string move(const Printer& printer, char axis, double mm)
{
    return control(printer, "moveCtrl_cmd", {{"axis", std::string(1, axis)}, {"delta", std::clamp(mm, -50., 50.)}});
}

std::string extrude(const Printer& printer, double mm)
{
    return control(printer, "extrudeCtrl_cmd", {{"axis", "e"}, {"delta", std::clamp(mm, -50., 50.)}});
}

std::string set_slot(const Printer& printer, int slot, const std::string& material, const std::string& color)
{
    return control(printer, "msConfig_cmd", {{"slot", slot}, {"mt", material}, {"rgb", boost::to_upper_copy(color)}});
}

std::string feed_slot(const Printer& printer, int slot, FeedAction action)
{
    return control(printer, "ms_cmd", {{"action", int(action)}, {"slot", slot}});
}

std::string print_file(const Printer& printer, const std::string& file, bool level, const std::vector<Mapping>& mappings)
{
    json body                    = request(printer);
    body["fileName"]             = file;
    body["levelingBeforePrint"]  = level;
    body["firstLayerInspection"] = false;
    body["flowCalibration"]      = false;
    body["timeLapseVideo"]       = false;
    body["useMatlStation"]       = !mappings.empty();
    body["gcodeToolCnt"]         = mappings.size();
    body["materialMappings"]     = json::array();
    for (const Mapping& m : mappings)
        body["materialMappings"].push_back({{"toolId", m.tool.tool_id},
                                            {"slotId", m.slot.slot_id},
                                            {"materialName", m.tool.material_name},
                                            {"toolMaterialColor", m.tool.material_color},
                                            {"slotMaterialColor", m.slot.material_color}});
    return dump(body);
}

const std::vector<std::string>& slot_materials()
{
    static const std::vector<std::string> names{"PLA", "PLA-CF", "PETG", "PETG-CF", "ABS", "TPU", "SILK",
                                                "PA", "PA-CF", "PAHT-CF", "PC", "PC-ABS", "PET-CF", "PPS-CF"};
    return names;
}

// From Orca-Flashforge, Palette::color_lib and Palette::u1_color_lib.
const std::vector<std::string>& slot_colors(Model model)
{
    static const std::vector<std::string> ad5x{"#FFFFFF", "#FEF043", "#DCF478", "#0ACC38", "#067749", "#0C6283", "#0DE2A0", "#75D9F3",
                                               "#45A8F9", "#2750E0", "#46328E", "#A03CF7", "#F330F9", "#D4B0DC", "#F95D73", "#F72224",
                                               "#7C4B00", "#F98D33", "#FDEBD5", "#D3C4A3", "#AF7836", "#898989", "#BCBCBC", "#161616"};
    static const std::vector<std::string> creator5{"#FFFFFF", "#FFF245", "#DEF578", "#21CC3D", "#167A4B", "#156682", "#24E4A0", "#7BD9F0",
                                                   "#4CAAF8", "#2E54DD", "#48358C", "#A341F7", "#F435F6", "#D584DE", "#FA6173", "#F82D29",
                                                   "#805003", "#F9903B", "#FCEBD7", "#D5C5A1", "#B17C38", "#8C8C89", "#BEBEBE", "#1B1B1B"};
    return capabilities(model).nozzle_array ? creator5 : ad5x;
}

std::string to_text(const Printer& printer)
{
    return dump({{"name", printer.name}, {"host", printer.host}, {"code", printer.check_code}});
}

bool from_text(const std::string& serial_number, const std::string& saved, Printer& printer)
{
    const json entry = json::parse(saved, nullptr, false);
    if (serial_number.empty() || !entry.is_object())
        return false;
    printer = {text(entry, "name"), text(entry, "host"), serial_number, text(entry, "code")};
    return true;
}

std::string host_only(const std::string& address)
{
    std::string host = boost::trim_copy(address);
    if (const size_t scheme = host.find("://"); scheme != std::string::npos)
        host.erase(0, scheme + 3);
    host = host.substr(0, host.find_first_of("/?#"));
    if (const size_t user = host.rfind('@'); user != std::string::npos)
        host.erase(0, user + 1);
    // The local API is IPv4 only, so a colon starts a port.
    return host.substr(0, host.find(':'));
}

std::string camera_stream(const Printer& printer, const std::string& url)
{
    return boost::istarts_with(url, "http://") && host_only(url) == printer.host ? url : std::string();
}

void post(const Printer& printer, const std::string& path, const std::string& body,
          std::function<void(std::string reply, std::string error)> done)
{
    Http http = Http::post("http://" + printer.host + ":8898/" + path);
    http.header("Content-Type", "application/json")
        .timeout_connect(4)
        .timeout_max(15)
        .set_post_body(body)
        .on_complete([done](std::string reply, unsigned) { done(std::move(reply), {}); })
        .on_error([done, path](std::string, std::string error, unsigned status) {
            BOOST_LOG_TRIVIAL(info) << "[Flashforge LAN] " << path << " failed: HTTP " << status << " " << error;
            done({}, error.empty() ? "HTTP " + std::to_string(status) : error);
        })
        .perform();
}

}} // namespace Slic3r::FlashforgeLan
