#include <catch2/catch_all.hpp>

#include <nlohmann/json.hpp>

#include "slic3r/Utils/FlashforgeLan.hpp"

// Not all of Slic3r, whose own Model would clash.
using namespace Slic3r::FlashforgeLan;
using Slic3r::FlashforgeMaterialSlot;
using json = nlohmann::json;

namespace {
const Printer printer{"P", "10.0.0.5", "SN1", "code"};

json args_of(const std::string& body, const std::string& cmd)
{
    const json j = json::parse(body);
    CHECK(j.at("serialNumber") == "SN1");
    CHECK(j.at("checkCode") == "code");
    CHECK(j.at("payload").at("cmd") == cmd);
    return j.at("payload").at("args");
}
} // namespace

TEST_CASE("Flashforge product id is decimal as a number and hexadecimal as a string", "[Flashforge]")
{
    const auto [pid, model] = GENERATE(table<std::string, Model>({{"35", Model::Adventurer5M},
                                                                  {"\"0023\"", Model::Adventurer5M},
                                                                  {"36", Model::Adventurer5MPro},
                                                                  {"\"0026\"", Model::AD5X},
                                                                  {"\"0029\"", Model::Creator5Pro},
                                                                  {"\"zz\"", Model::Unknown},
                                                                  {"null", Model::Unknown}}));
    Status      status;
    std::string error;
    REQUIRE(parse_status(R"({"code":0,"detail":{"pid":)" + pid + "}}", status, error));
    CHECK(status.model == model);
}

TEST_CASE("Flashforge status of a printing AD5X", "[Flashforge]")
{
    Status      status;
    std::string error;
    REQUIRE(parse_status(R"({"code":0,"message":"Success","detail":{"pid":"0026","name":"Shop","status":"printing",
        "rightTemp":219.5,"rightTargetTemp":220,"platTemp":"55.1","platTargetTemp":55,"chamberTemp":0,
        "printFileName":"a.3mf","printProgress":0.25,"printLayer":3,"targetPrintLayer":12,"estimatedTime":61.5,
        "lightStatus":"open","doorStatus":"close","hasMatlStation":1,
        "matlStationInfo":{"currentSlot":2,"slotCnt":4,"stateAction":1,"stateStep":2,
            "slotInfos":[{"slotId":1,"hasFilament":true,"materialName":"PLA","materialColor":"#FFFFFF"}]}}})",
                         status, error));
    REQUIRE(status.nozzles.size() == 1);
    CHECK(status.nozzles[0].target == 220);
    CHECK(status.bed.current == Catch::Approx(55.1));
    CHECK_FALSE(status.chamber);
    CHECK(status.progress == 0.25);
    CHECK(status.remaining_s == 61);
    CHECK(status.light == true);
    CHECK(status.door_open == false);
    CHECK_FALSE(status.internal_fan);
    CHECK(status.can_pause());
    CHECK(status.job_active());
    CHECK_FALSE(status.idle());
    CHECK(status.has_material_station);
    CHECK(status.current_slot == 2);
    CHECK(status.station_busy);
    REQUIRE(status.slots.size() == 1);
}

TEST_CASE("Flashforge status reads every tool of a tool changer", "[Flashforge]")
{
    Status      status;
    std::string error;
    REQUIRE(parse_status(R"({"code":0,"detail":{"pid":"0028","status":"ready","nozzleTemps":[20,21,22,23],
        "nozzleTargetTemps":[0,0,200,0],"chamberTemp":-108}})", status, error));
    REQUIRE(status.nozzles.size() == 4);
    CHECK(status.nozzles[2].target == 200);
    CHECK_FALSE(status.chamber);
    CHECK(status.idle());
}

TEST_CASE("Flashforge replies that are failures or malformed are refused with a reason", "[Flashforge]")
{
    const std::string body = GENERATE(as<std::string>{}, "", "<html>", "[]", R"({"code":-2,"message":"Lan mode error"})",
                                      R"({"code":1,"message":"Access code is different"})", R"({"code":0})",
                                      R"({"code":0,"detail":"offline"})");
    Status      status;
    std::string error;
    bool        ok = true;
    REQUIRE_NOTHROW(ok = parse_status(body, status, error));
    CHECK_FALSE(ok);
    CHECK_FALSE(error.empty());
}

TEST_CASE("Flashforge heater commands change one heater only", "[Flashforge]")
{
    json args = args_of(set_bed(printer, Model::Adventurer5M, 60), "temperatureCtl_cmd");
    CHECK(args == json{{"platform", 60}, {"rightNozzle", -200}, {"leftNozzle", -200}, {"chamber", -200}});

    args = args_of(set_nozzle(printer, Model::Adventurer5M, 0, 0), "temperatureCtl_cmd");
    CHECK(args["rightNozzle"] == -100); // off
    CHECK(args["platform"] == -200);

    args = args_of(set_nozzle(printer, Model::Creator5, 1, 210), "temperatureCtl_cmd");
    CHECK(args["nozzles"] == json::array({-200, 210, -200, -200}));
    CHECK(args["rightNozzle"] == -200);
    args = args_of(set_nozzle(printer, Model::Creator5, 1, 0), "temperatureCtl_cmd");
    CHECK(args["nozzles"][1] == 0);
}

TEST_CASE("Flashforge commands stay within the printer's limits", "[Flashforge]")
{
    CHECK(args_of(set_nozzle(printer, Model::Adventurer5M, 0, 999), "temperatureCtl_cmd")["rightNozzle"] == 280);
    CHECK(args_of(set_bed(printer, Model::AD5X, 999), "temperatureCtl_cmd")["platform"] == 110);
    CHECK(args_of(set_chamber(printer, Model::Creator5Pro, 999), "temperatureCtl_cmd")["chamber"] == 80);
    CHECK(args_of(set_chamber(printer, Model::AD5X, 50), "temperatureCtl_cmd")["chamber"] == -200);
    CHECK(args_of(set_speed(printer, 900), "printerCtl_cmd") == json{{"speed", 150}});
    CHECK(args_of(set_z_offset(printer, -9), "printerCtl_cmd") == json{{"zAxisCompensation", -1.0}});
    CHECK(args_of(set_cooling_fan(printer, Model::Adventurer5M, 50), "printerCtl_cmd") == json{{"coolingFan", 50}});
    CHECK(args_of(set_cooling_fan(printer, Model::AD5X, 100), "printerCtl_cmd") == json{{"coolingFan", 255}});
}

TEST_CASE("Flashforge files come with details where the firmware has them", "[Flashforge]")
{
    std::vector<File> files;
    std::string       error;
    REQUIRE(parse_files(R"({"code":0,"gcodeList":["a.3mf"],"gcodeListDetail":[{"gcodeFileName":"a.3mf","printingTime":90,
        "useMatlStation":true,"gcodeToolDatas":[{"toolId":1,"materialName":"PLA","materialColor":"#FF0000","slotId":3}]}]})", files, error));
    REQUIRE(files.size() == 1);
    CHECK(files[0].printing_time_s == 90);
    CHECK(files[0].use_material_station);
    REQUIRE(files[0].tools.size() == 1);
    CHECK(files[0].tools[0].tool_id == 1);
    CHECK(files[0].tools[0].slot_id == 3);

    REQUIRE(parse_files(R"({"code":0,"gcodeList":["a.gcode",5,"b.gcode"]})", files, error));
    CHECK(files.size() == 2);
}

TEST_CASE("Flashforge print request maps tools to slots", "[Flashforge]")
{
    FlashforgeMaterialSlot slot{3, true, "PLA", "#00FF00"};
    json body = json::parse(print_file(printer, "a.3mf", true, {{{1, "PLA", "#FF0000"}, slot}}));
    CHECK(body["useMatlStation"] == true);
    CHECK(body["gcodeToolCnt"] == 1);
    CHECK(body["materialMappings"][0] == json{{"toolId", 1}, {"slotId", 3}, {"materialName", "PLA"},
                                              {"toolMaterialColor", "#FF0000"}, {"slotMaterialColor", "#00FF00"}});
    CHECK(json::parse(print_file(printer, "a.gcode", false, {}))["useMatlStation"] == false);
}

TEST_CASE("Flashforge printer that stays idle after a start command did not start", "[Flashforge]")
{
    const auto [state, waiting] = GENERATE(table<std::string, bool>({{"ready", true}, {"completed", true}, {"cancel", true}, {"error", true},
                                                                     {"busy", false}, {"heating", false}, {"calibrate_doing", false}, {"printing", false}}));
    Status      status;
    std::string error;
    REQUIRE(parse_status(R"({"code":0,"detail":{"status":")" + state + R"(","errorCode":"E0042"}})", status, error));
    CHECK(status.waiting() == waiting);
    CHECK_THAT(not_started(status), Catch::Matchers::ContainsSubstring("E0042"));
}

TEST_CASE("Flashforge printer that refuses a print as busy points to its display", "[Flashforge]")
{
    std::string error;
    CHECK_FALSE(check_reply(R"({"code":2,"message":"Printer is busy"})", error));
    CHECK_THAT(error, Catch::Matchers::ContainsSubstring("Check the display"));
}

TEST_CASE("Flashforge camera is only opened on the printer itself", "[Flashforge]")
{
    CHECK(camera_stream(printer, "http://10.0.0.5:8080/?action=stream") == "http://10.0.0.5:8080/?action=stream");
    CHECK(camera_stream(printer, "http://10.0.0.50:8080/").empty());
    CHECK(camera_stream(printer, "http://10.0.0.5@example.com/").empty());
    CHECK(camera_stream(printer, "file:///etc/passwd").empty());
    CHECK(camera_stream(printer, "").empty());
}

TEST_CASE("Flashforge saved printers survive a round trip", "[Flashforge]")
{
    Printer loaded;
    REQUIRE(from_text("SN1", to_text(printer), loaded));
    CHECK(loaded.name == "P");
    CHECK(loaded.host == "10.0.0.5");
    CHECK(loaded.check_code == "code");
    CHECK_FALSE(from_text("SN1", "garbage", loaded));
    CHECK(host_only(" http://10.0.0.5:8898/x ") == "10.0.0.5");
}
