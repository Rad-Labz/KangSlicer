#include "FlashforgeDevicePage.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <thread>

#include <boost/algorithm/string.hpp>
#include <wx/dcmemory.h>
#include <wx/listbox.h>
#include <wx/sizer.h>
#include <wx/statbmp.h>
#include <wx/statbox.h>
#include <wx/webview.h>
#include <wx/wrapsizer.h>
#include <wx/wupdlock.h>

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "GUI_Utils.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/LabeledStaticBox.hpp"
#include "Widgets/ProgressBar.hpp"
#include "Widgets/TextInput.hpp"
#include "Widgets/WebView.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"

namespace Slic3r { namespace GUI {

namespace Lan = FlashforgeLan;

namespace {

constexpr int         POLL_MS          = 3000;
constexpr const char* PRINTERS_SECTION = "flashforge_lan_printers";
constexpr const char* SELECTED_KEY     = "flashforge_lan_selected";
// Below this the filament is solid and the extruder only grinds it.
constexpr double MIN_EXTRUDE_TEMP = 170;

wxString duration(int seconds)
{
    return seconds >= 3600 ? wxString::Format("%dh %02dm", seconds / 3600, seconds / 60 % 60) :
                             wxString::Format("%dm %02ds", seconds / 60, seconds % 60);
}

wxString state_text(const std::string& state)
{
    static const std::vector<std::pair<const char*, const char*>> names{
        {"ready", L("Ready")},         {"busy", L("Busy")},           {"calibrate_doing", L("Calibrating")},
        {"error", L("Error")},         {"heating", L("Heating")},     {"printing", L("Printing")},
        {"pausing", L("Pausing")},     {"pause", L("Paused")},        {"paused", L("Paused")},
        {"canceling", L("Canceling")}, {"cancel", L("Canceled")},     {"completed", L("Completed")}};
    for (const auto& [key, name] : names)
        if (state == key)
            return _L(name);
    return from_u8(state);
}

Button* make_button(wxWindow* parent, const wxString& label, std::function<void()> action, ButtonStyle style = ButtonStyle::Regular)
{
    auto* button = new Button(parent, label);
    button->SetStyle(style, ButtonType::Window);
    button->Bind(wxEVT_BUTTON, [action = std::move(action)](wxCommandEvent&) { action(); });
    return button;
}

wxStaticBoxSizer* make_group(wxWindow* parent, const wxString& title)
{
    return new wxStaticBoxSizer(new LabeledStaticBox(parent, title), wxVERTICAL);
}

wxBitmap swatch(wxWindow* window, const std::string& color)
{
    const wxSize size = window->FromDIP(wxSize(16, 16));
    wxBitmap     bitmap(size);
    wxMemoryDC   dc(bitmap);
    const wxColour fill(from_u8(color));
    dc.SetBackground(*wxWHITE_BRUSH);
    dc.Clear();
    dc.SetPen(*wxGREY_PEN);
    dc.SetBrush(fill.IsOk() ? wxBrush(fill) : *wxTRANSPARENT_BRUSH);
    dc.DrawRectangle(wxPoint(0, 0), size);
    dc.SelectObject(wxNullBitmap);
    return bitmap;
}

int color_distance(const std::string& a, const std::string& b)
{
    const wxColour x(from_u8(a)), y(from_u8(b));
    if (!x.IsOk() || !y.IsOk())
        return 3 * 255 * 255;
    const int r = x.Red() - y.Red(), g = x.Green() - y.Green(), l = x.Blue() - y.Blue();
    return r * r + g * g + l * l;
}

class FormDialog : public DPIDialog
{
public:
    FormDialog(wxWindow* parent, const wxString& title) : DPIDialog(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    {
        SetBackgroundColour(*wxWHITE);
        m_grid = new wxFlexGridSizer(2, FromDIP(8), FromDIP(12));
        m_grid->AddGrowableCol(1);
    }

    void add_row(const wxString& label, wxWindow* field)
    {
        m_grid->Add(new Label(this, label), 0, wxALIGN_CENTER_VERTICAL);
        m_grid->Add(field, 1, wxEXPAND);
    }

    TextInput* add_text(const wxString& label, const std::string& value)
    {
        auto* input = new TextInput(this, from_u8(value), "", "", wxDefaultPosition, FromDIP(wxSize(260, 26)));
        add_row(label, input);
        return input;
    }

    ComboBox* add_choice(const wxString& label)
    {
        auto* box = new ComboBox(this, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(260, 26)), 0, nullptr, wxCB_READONLY);
        add_row(label, box);
        return box;
    }

    // Shows the form; true when it was confirmed.
    bool run(const wxString& note = {})
    {
        auto* top = new wxBoxSizer(wxVERTICAL);
        if (!note.empty()) {
            auto* text = new Label(this, note);
            text->Wrap(FromDIP(380));
            top->Add(text, 0, wxALL, FromDIP(15));
        }
        top->Add(m_grid, 0, wxEXPAND | wxALL, FromDIP(15));
        auto* buttons = new DialogButtons(this, {"OK", "Cancel"});
        buttons->GetOK()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
        buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
        top->Add(buttons, 0, wxEXPAND);
        SetSizerAndFit(top);
        CentreOnParent();
        wxGetApp().UpdateDlgDarkUI(this);
        return ShowModal() == wxID_OK;
    }

protected:
    void on_dpi_changed(const wxRect&) override { Fit(); }

private:
    wxFlexGridSizer* m_grid;
};

std::string text_of(TextInput* input) { return boost::trim_copy(into_u8(input->GetTextCtrl()->GetValue())); }

} // namespace

FlashforgeDevicePage::FlashforgeDevicePage(wxWindow* parent) : wxPanel(parent), m_timer(this)
{
    SetBackgroundColour(*wxWHITE);
    const int gap = FromDIP(8);

    auto* bar      = new wxBoxSizer(wxHORIZONTAL);
    m_printer_list = new ComboBox(this, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(300, 28)), 0, nullptr, wxCB_READONLY);
    m_printer_list->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& evt) {
        if (const int i = evt.GetSelection(); i >= 0 && i < int(m_printers.size()))
            select_printer(m_printers[i].serial_number);
    });
    m_find   = make_button(this, _L("Find printers"), [this] { discover(); });
    auto* add = make_button(this, _L("Add"), [this] { edit_printer(true, {}); });
    m_edit   = make_button(this, _L("Edit"), [this] {
        if (const auto* printer = current())
            edit_printer(false, *printer);
    });
    m_remove = make_button(this, _L("Remove"), [this] { remove_printer(); });
    bar->Add(m_printer_list, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    for (Button* button : {m_find, add, m_edit, m_remove})
        bar->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    m_message = new Label(this, "");
    bar->Add(m_message, 1, wxALIGN_CENTER_VERTICAL);

    m_scroll = new wxScrolledWindow(this);
    m_scroll->SetScrollRate(0, FromDIP(15));
    m_scroll->SetBackgroundColour(*wxWHITE);

    // Left: the job, the camera and the files. Right: the model's controls.
    auto* left = new wxBoxSizer(wxVERTICAL);

    auto* job = make_group(m_scroll, _L("Printer"));
    m_summary = new Label(m_scroll, "");
    m_job     = new Label(m_scroll, "");
    m_progress = new ProgressBar(m_scroll, wxID_ANY, 100, wxDefaultPosition, FromDIP(wxSize(420, 8)));
    m_progress->SetHeight(FromDIP(8));
    auto* job_buttons = new wxBoxSizer(wxHORIZONTAL);
    m_pause = make_button(m_scroll, _L("Pause"), [this] {
        if (const auto* printer = current())
            control(Lan::job(*printer, m_status.can_resume() ? Lan::JobAction::Resume : Lan::JobAction::Pause));
    });
    m_stop = make_button(m_scroll, _L("Stop"), [this] {
        const auto* printer = current();
        if (printer == nullptr)
            return;
        const std::string body = Lan::job(*printer, Lan::JobAction::Cancel);
        const unsigned generation = m_generation;
        MessageDialog dlg(this, _L("Stop the print? It cannot be resumed."), _L("Stop"), wxYES_NO | wxICON_WARNING);
        if (dlg.ShowModal() == wxID_YES && generation == m_generation)
            control(body);
    }, ButtonStyle::Alert);
    m_clear_plate = make_button(m_scroll, _L("Plate is empty"), [this] {
        if (const auto* printer = current())
            control(Lan::clear_platform(*printer));
    });
    m_clear_plate->SetToolTip(_L("Confirms that the finished print was removed, so the printer accepts the next one."));
    for (Button* button : {m_pause, m_stop, m_clear_plate})
        job_buttons->Add(button, 0, wxRIGHT, gap);
    job->Add(m_summary, 0, wxALL | wxEXPAND, gap);
    job->Add(m_job, 0, wxLEFT | wxRIGHT | wxBOTTOM | wxEXPAND, gap);
    job->Add(m_progress, 0, wxLEFT | wxRIGHT | wxBOTTOM | wxEXPAND, gap);
    job->Add(job_buttons, 0, wxLEFT | wxRIGHT | wxBOTTOM, gap);
    left->Add(job, 0, wxEXPAND | wxBOTTOM, gap);

    auto* camera   = make_group(m_scroll, _L("Camera"));
    m_camera_panel = new wxPanel(m_scroll, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(480, 360)));
    m_camera_panel->SetMinSize(FromDIP(wxSize(480, 360)));
    m_camera_panel->SetSizer(new wxBoxSizer(wxVERTICAL));
    m_camera_panel->Hide();
    m_camera_button = make_button(m_scroll, _L("Show camera"), [this] { toggle_camera(); });
    camera->Add(m_camera_panel, 0, wxALL | wxEXPAND, gap);
    camera->Add(m_camera_button, 0, wxALL, gap);
    left->Add(camera, 0, wxEXPAND | wxBOTTOM, gap);

    auto* files = make_group(m_scroll, _L("Files on the printer"));
    m_file_list = new wxListBox(m_scroll, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(480, 180)));
    m_file_list->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { update_values(); });
    auto* file_buttons = new wxBoxSizer(wxHORIZONTAL);
    m_print_file = make_button(m_scroll, _L("Print"), [this] { print_selected_file(); }, ButtonStyle::Confirm);
    file_buttons->Add(m_print_file, 0, wxRIGHT, gap);
    file_buttons->Add(make_button(m_scroll, _L("Refresh"), [this] { refresh_files(); }));
    files->Add(m_file_list, 1, wxALL | wxEXPAND, gap);
    files->Add(file_buttons, 0, wxLEFT | wxRIGHT | wxBOTTOM, gap);
    left->Add(files, 0, wxEXPAND);

    m_controls = new wxPanel(m_scroll);
    m_controls->SetBackgroundColour(*wxWHITE);
    m_controls->SetSizer(new wxBoxSizer(wxVERTICAL));

    auto* columns = new wxBoxSizer(wxHORIZONTAL);
    columns->Add(left, 1, wxEXPAND | wxRIGHT, 2 * gap);
    columns->Add(m_controls, 1, wxEXPAND);
    m_scroll->SetSizer(columns);

    auto* top = new wxBoxSizer(wxVERTICAL);
    top->Add(bar, 0, wxEXPAND | wxALL, 2 * gap);
    top->Add(m_scroll, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 2 * gap);
    SetSizer(top);

    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { poll(); }, m_timer.GetId());

    load_printers();
    fill_printer_list();
    rebuild_controls();
    update_values();
}

bool FlashforgeDevicePage::Show(bool show)
{
    const bool changed = wxPanel::Show(show);
    if (show && IsShownOnScreen()) {
        import_preset_printer();
        if (!m_timer.IsRunning())
            m_timer.Start(POLL_MS);
        poll();
        if (m_files.empty())
            refresh_files();
    } else if (!show) {
        m_timer.Stop();
        stop_camera();
    }
    return changed;
}

// ---- printers ----------------------------------------------------------------

void FlashforgeDevicePage::load_printers()
{
    AppConfig* config = wxGetApp().app_config;
    if (config->has_section(PRINTERS_SECTION))
        for (const auto& [serial, text] : config->get_section(PRINTERS_SECTION)) {
            Lan::Printer printer;
            if (Lan::from_text(serial, text, printer))
                m_printers.push_back(std::move(printer));
        }
    m_serial = config->get(SELECTED_KEY);
    if (current() == nullptr)
        m_serial = m_printers.empty() ? std::string() : m_printers.front().serial_number;
}

void FlashforgeDevicePage::save_printers()
{
    std::map<std::string, std::string> section;
    for (const Lan::Printer& printer : m_printers)
        section[printer.serial_number] = Lan::to_text(printer);
    wxGetApp().app_config->set_section(PRINTERS_SECTION, section);
    wxGetApp().app_config->set(SELECTED_KEY, m_serial);
    wxGetApp().app_config->save();
}

const Lan::Printer* FlashforgeDevicePage::current() const
{
    const auto it = std::find_if(m_printers.begin(), m_printers.end(), [this](const auto& p) { return p.serial_number == m_serial; });
    return it == m_printers.end() ? nullptr : &*it;
}

// The preset's connection is the one uploads use, so it wins over a saved one of the same printer.
void FlashforgeDevicePage::import_preset_printer()
{
    if (wxGetApp().preset_bundle == nullptr)
        return;
    const DynamicPrintConfig& config = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    const auto* host_type = config.option<ConfigOptionEnum<PrintHostType>>("host_type");
    if (host_type == nullptr || host_type->value != htFlashforge)
        return;
    auto value = [&config](const char* key) {
        const auto* opt = config.option<ConfigOptionString>(key);
        return opt == nullptr ? std::string() : boost::trim_copy(opt->value);
    };
    Lan::Printer printer{{}, Lan::host_only(value("print_host")), value("flashforge_serial_number"), value("printhost_apikey")};
    if (!printer.complete())
        return;

    const auto it = std::find_if(m_printers.begin(), m_printers.end(),
                                 [&printer](const auto& p) { return p.serial_number == printer.serial_number; });
    if (it != m_printers.end() && it->host == printer.host && it->check_code == printer.check_code) {
        if (m_serial != printer.serial_number)
            select_printer(printer.serial_number);
        return;
    }
    const std::string serial = printer.serial_number;
    if (it == m_printers.end())
        m_printers.push_back(std::move(printer));
    else {
        it->host       = printer.host;
        it->check_code = printer.check_code;
    }
    select_printer(serial);
}

void FlashforgeDevicePage::fill_printer_list()
{
    m_printer_list->Clear();
    int selection = wxNOT_FOUND;
    for (const Lan::Printer& printer : m_printers) {
        const std::string name  = printer.name.empty() ? printer.serial_number : printer.name;
        const int         index = m_printer_list->Append(from_u8(name + " (" + printer.host + ")"));
        if (printer.serial_number == m_serial)
            selection = index;
    }
    m_printer_list->SetSelection(selection);
}

void FlashforgeDevicePage::select_printer(const std::string& serial_number)
{
    ++m_generation;
    m_serial  = serial_number;
    m_status  = {};
    m_online  = false;
    m_polling = false;
    m_failed_polls = 0;
    m_files.clear();
    m_file_list->Clear();
    stop_camera();
    save_printers();
    fill_printer_list();
    set_message(current() ? _L("Connecting...") : wxString(), false);
    rebuild_controls();
    update_values();
    if (IsShownOnScreen()) {
        poll();
        refresh_files();
    }
}

void FlashforgeDevicePage::edit_printer(bool add, Lan::Printer printer)
{
    FormDialog  dlg(this, add ? _L("Add FlashForge printer") : _L("Edit FlashForge printer"));
    auto*       name   = dlg.add_text(_L("Name"), printer.name);
    auto*       host   = dlg.add_text(_L("IP address"), printer.host);
    auto*       serial = dlg.add_text(_L("Serial number"), printer.serial_number);
    auto*       code   = dlg.add_text(_L("Access code"), printer.check_code);
    const std::string old_serial = add ? std::string() : printer.serial_number;
    if (!dlg.run(_L("Turn on LAN mode in the printer's network settings. The printer then shows its access code.")))
        return;

    printer = {text_of(name), Lan::host_only(text_of(host)), text_of(serial), text_of(code)};
    if (!printer.complete()) {
        show_error(this, _L("The IP address, the serial number and the access code are all required."));
        return;
    }
    m_printers.erase(std::remove_if(m_printers.begin(), m_printers.end(),
                                    [&](const auto& p) { return p.serial_number == printer.serial_number || p.serial_number == old_serial; }),
                     m_printers.end());
    const std::string selected = printer.serial_number;
    m_printers.push_back(std::move(printer));
    select_printer(selected);
}

void FlashforgeDevicePage::remove_printer()
{
    const auto* printer = current();
    if (printer == nullptr)
        return;
    MessageDialog dlg(this, _L("Remove this printer from the list? The printer itself is not changed."), _L("Remove"), wxYES_NO | wxICON_QUESTION);
    if (dlg.ShowModal() != wxID_YES)
        return;
    m_printers.erase(std::remove_if(m_printers.begin(), m_printers.end(), [this](const auto& p) { return p.serial_number == m_serial; }),
                     m_printers.end());
    select_printer(m_printers.empty() ? std::string() : m_printers.front().serial_number);
}

void FlashforgeDevicePage::discover()
{
    if (m_discovering)
        return;
    m_discovering = true;
    m_find->Enable(false);
    set_message(_L("Searching the local network..."), false);
    std::thread([this, alive = std::weak_ptr<int>(m_alive)] {
        std::vector<FlashforgeDiscoveredPrinter> found;
        wxString                                 error;
        Flashforge::discover_printers(found, error, 5000);
        if (wxTheApp == nullptr)
            return;
        wxGetApp().CallAfter([this, alive, found = std::move(found), error] {
            if (alive.expired())
                return;
            m_discovering = false;
            m_find->Enable(true);
            if (found.empty()) {
                set_message(error, true);
                return;
            }
            set_message({}, false);
            FormDialog dlg(this, _L("Find printers"));
            ComboBox*  list = dlg.add_choice(_L("Printer"));
            for (const auto& printer : found)
                list->Append(from_u8(printer.name + " (" + printer.ip_address + ")"));
            list->SetSelection(0);
            if (!dlg.run() || list->GetSelection() < 0)
                return;
            const auto&  chosen = found[list->GetSelection()];
            Lan::Printer printer{chosen.name, chosen.ip_address, chosen.serial_number, {}};
            for (const Lan::Printer& known : m_printers)
                if (known.serial_number == printer.serial_number)
                    printer.check_code = known.check_code;
            edit_printer(true, std::move(printer));
        });
    }).detach();
}

// ---- requests ----------------------------------------------------------------

void FlashforgeDevicePage::request(const std::string& path, const std::string& body, ReplyFn done, std::function<void(const std::string&)> failed)
{
    const auto* printer = current();
    if (printer == nullptr)
        return;
    Lan::post(*printer, path, body,
              [this, alive = std::weak_ptr<int>(m_alive), generation = m_generation, done = std::move(done),
               failed = std::move(failed)](std::string reply, std::string error) {
                  if (wxTheApp == nullptr)
                      return;
                  wxGetApp().CallAfter([=] {
                      if (alive.expired() || generation != m_generation)
                          return;
                      if (error.empty())
                          done(reply);
                      else
                          failed(error);
                  });
              });
}

void FlashforgeDevicePage::control(const std::string& body)
{
    request("control", body,
            [this](const std::string& reply) {
                std::string error;
                if (!Lan::check_reply(reply, error))
                    show_error(this, from_u8(error));
                poll();
            },
            [this](const std::string& error) { show_error(this, from_u8(error)); });
}

void FlashforgeDevicePage::poll()
{
    const auto* printer = current();
    if (printer == nullptr || m_polling)
        return;
    m_polling = true;
    auto failed = [this](const std::string& error) {
        m_polling = false;
        // One lost reply is common on Wi-Fi and must not clear a half-typed input.
        if (++m_failed_polls < 2 && m_online)
            return;
        m_online = false;
        set_message(from_u8(error), true);
        rebuild_controls();
        update_values();
    };
    request("detail", Lan::credentials(*printer),
            [this, failed](const std::string& reply) {
                Lan::Status status;
                std::string error;
                if (!Lan::parse_status(reply, status, error)) {
                    failed(error);
                    return;
                }
                m_polling      = false;
                m_failed_polls = 0;
                m_online       = true;
                m_status  = std::move(status);
                set_message(state_text(m_status.state), m_status.state == "error");
                rebuild_controls();
                update_values();
            },
            failed);
}

void FlashforgeDevicePage::refresh_files()
{
    const auto* printer = current();
    if (printer == nullptr)
        return;
    request("gcodeList", Lan::credentials(*printer),
            [this](const std::string& reply) {
                std::string error;
                if (!Lan::parse_files(reply, m_files, error))
                    set_message(from_u8(error), true);
                m_file_list->Clear();
                for (const Lan::File& file : m_files) {
                    wxString line = from_u8(file.name);
                    if (file.printing_time_s > 0)
                        line += "   " + duration(file.printing_time_s);
                    if (file.filament_g > 0)
                        line += wxString::Format("   %.1f g", file.filament_g);
                    m_file_list->Append(line);
                }
                update_values();
            },
            [](const std::string&) {}); // poll() reports a lost connection
}

void FlashforgeDevicePage::print_selected_file()
{
    const auto* printer = current();
    const int   index   = m_file_list->GetSelection();
    if (printer == nullptr || index < 0 || index >= int(m_files.size()))
        return;
    // Copies: polling goes on while the dialog is open.
    const Lan::Printer target     = *printer;
    const Lan::File    file       = m_files[index];
    const unsigned     generation = m_generation;

    std::vector<FlashforgeMaterialSlot> loaded;
    for (const auto& slot : m_status.slots)
        if (slot.has_filament)
            loaded.push_back(slot);
    const bool map_slots = file.use_material_station && !file.tools.empty();
    if (map_slots && loaded.empty()) {
        show_error(this, _L("This file needs the material station, but no slot has filament."));
        return;
    }

    FormDialog dlg(this, _L("Print from the printer"));
    auto*      level = new CheckBox(&dlg);
    dlg.add_row(_L("Level the bed before printing"), level);
    std::vector<ComboBox*> choices;
    if (map_slots)
        for (const Lan::FileTool& tool : file.tools) {
            ComboBox* box  = dlg.add_choice(wxString::Format(_L("Filament %d"), tool.tool_id + 1) + " (" + from_u8(tool.material_name) + ")");
            int       best = 0, best_score = std::numeric_limits<int>::max();
            for (size_t i = 0; i < loaded.size(); ++i) {
                box->Append(wxString::Format("%d: ", loaded[i].slot_id) + from_u8(loaded[i].material_name), swatch(this, loaded[i].material_color));
                // The material decides, the colour only among equal materials.
                const int score = color_distance(tool.material_color, loaded[i].material_color) +
                                  (boost::iequals(tool.material_name, loaded[i].material_name) ? 0 : 1000000);
                if (score < best_score) {
                    best       = int(i);
                    best_score = score;
                }
            }
            box->SetSelection(best);
            choices.push_back(box);
        }
    wxString note = from_u8(file.name) + "\n\n" + _L("Make sure the build plate is empty before you start.");
    if (file.tools.empty() && Lan::capabilities(m_status.model).nozzle_array)
        note += "\n\n" + _L("This printer does not report a stored file's filaments. Filament 1 prints from slot 1, filament 2 from slot 2, and so on.");
    if (!dlg.run(note))
        return;
    if (generation != m_generation)
        return;

    std::vector<Lan::Mapping> mappings;
    for (size_t i = 0; i < choices.size(); ++i) {
        const auto& slot = loaded[std::max(0, choices[i]->GetSelection())];
        if (!boost::iequals(slot.material_name, file.tools[i].material_name)) {
            show_error(this, wxString::Format(_L("Slot %d holds %s, but the file was sliced for %s."), slot.slot_id, from_u8(slot.material_name),
                                              from_u8(file.tools[i].material_name)));
            return;
        }
        mappings.push_back({file.tools[i], slot});
    }
    request("printGcode", Lan::print_file(target, file.name, level->GetValue(), mappings),
            [this](const std::string& reply) {
                std::string error;
                if (!Lan::check_reply(reply, error))
                    show_error(this, from_u8(error));
                poll();
            },
            [this](const std::string& error) { show_error(this, from_u8(error)); });
}

// ---- controls ----------------------------------------------------------------

void FlashforgeDevicePage::rebuild_controls()
{
    const std::string key = m_online ? std::to_string(int(m_status.model)) + "/" + std::to_string(m_status.nozzles.size()) + "/" +
                                           std::to_string(m_status.slots.size()) + "/" + (m_status.light ? "l" : "") :
                                       std::string();
    if (key == m_layout_key)
        return;
    m_layout_key = key;

    wxWindowUpdateLocker lock(m_controls);
    m_updaters.clear();
    wxSizer* sizer = m_controls->GetSizer();
    sizer->Clear(true);
    if (!m_online) {
        m_scroll->FitInside();
        Layout();
        return;
    }

    const Lan::Capabilities caps  = Lan::capabilities(m_status.model);
    const Lan::Model        model = m_status.model;
    const int               gap   = FromDIP(8);

    auto send = [this](auto make) {
        if (const auto* printer = current())
            control(make(*printer));
    };
    // A row: name, live value, input and a button applying the input.
    auto add_input = [this](wxFlexGridSizer* grid, const wxString& name, std::function<wxString()> value, int max,
                                 std::function<void(int)> apply) {
        grid->Add(new Label(m_controls, name), 0, wxALIGN_CENTER_VERTICAL);
        auto* live = new Label(m_controls, "");
        live->SetMinSize(FromDIP(wxSize(100, -1)));
        grid->Add(live, 0, wxALIGN_CENTER_VERTICAL);
        auto* input = new TextInput(m_controls, "", "", "", wxDefaultPosition, FromDIP(wxSize(70, 26)), wxTE_PROCESS_ENTER);
        grid->Add(input, 0, wxALIGN_CENTER_VERTICAL);
        auto commit = [this, input, max, apply] {
            long number = 0;
            if (!input->GetTextCtrl()->GetValue().Trim().Trim(false).ToLong(&number) || number < 0 || number > max) {
                // Deferred, as every dialog opened from here: a poll during the dialog may rebuild the
                // controls and destroy the one whose event is being handled.
                CallAfter([this, max] { show_error(this, wxString::Format(_L("Enter a whole number from 0 to %d."), max)); });
                return;
            }
            apply(int(number));
            input->GetTextCtrl()->Clear();
        };
        input->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [commit](wxCommandEvent&) { commit(); });
        grid->Add(make_button(m_controls, _L("Set"), commit), 0, wxALIGN_CENTER_VERTICAL);
        m_updaters.push_back([live, value] { live->SetLabel(value()); });
    };
    auto new_grid = [gap] { return new wxFlexGridSizer(4, gap, 2 * gap); };
    // Call before creating the contents: a static box covers siblings created before it.
    auto add_group = [&](const wxString& title, auto* content) {
        auto* group = make_group(m_controls, title);
        group->Add(content, 0, wxALL | wxEXPAND, gap);
        sizer->Add(group, 0, wxEXPAND | wxBOTTOM, gap);
        return content;
    };
    auto heater_text = [](const Lan::Heater& heater) {
        return wxString::Format("%.0f / %.0f ", heater.current, heater.target) + _L("\u2103");
    };

    auto* heaters = add_group(_L("Temperature"), new_grid());
    for (size_t i = 0; i < m_status.nozzles.size(); ++i)
        add_input(heaters, m_status.nozzles.size() == 1 ? _L("Nozzle") : wxString::Format(_L("Nozzle %d"), int(i) + 1),
                  [=] { return i < m_status.nozzles.size() ? heater_text(m_status.nozzles[i]) : wxString(); }, caps.max_nozzle_temp,
                  [=](int v) { send([&](const auto& p) { return Lan::set_nozzle(p, model, i, v); }); });
    add_input(heaters, _L("Bed"), [=] { return heater_text(m_status.bed); }, caps.max_bed_temp,
              [=](int v) { send([&](const auto& p) { return Lan::set_bed(p, model, v); }); });
    if (caps.max_chamber_temp > 0)
        add_input(heaters, _L("Chamber"), [=] { return m_status.chamber ? heater_text(*m_status.chamber) : wxString("-"); }, caps.max_chamber_temp,
                  [=](int v) { send([&](const auto& p) { return Lan::set_chamber(p, model, v); }); });

    auto* tuning = add_group(_L("Adjust"), new_grid());
    add_input(tuning, _L("Speed"), [=] { return wxString::Format("%d %%", m_status.speed_percent); }, 150,
              [=](int v) { send([&](const auto& p) { return Lan::set_speed(p, v); }); });
    auto fan_text = [caps](int value) { return wxString::Format("%d %%", int(std::lround(100. * value / caps.fan_scale))); };
    add_input(tuning, _L("Part cooling fan"), [=] { return fan_text(m_status.cooling_fan); }, 100,
              [=](int v) { send([&](const auto& p) { return Lan::set_cooling_fan(p, model, v); }); });
    if (caps.chamber_fan)
        add_input(tuning, _L("Chamber fan"), [=] { return fan_text(m_status.chamber_fan); }, 100,
                  [=](int v) { send([&](const auto& p) { return Lan::set_chamber_fan(p, model, v); }); });
    // Z offset in steps, so that no mistyped number drives the nozzle into the plate.
    tuning->Add(new Label(m_controls, _L("Z offset")), 0, wxALIGN_CENTER_VERTICAL);
    auto* z_live = new Label(m_controls, "");
    tuning->Add(z_live, 0, wxALIGN_CENTER_VERTICAL);
    auto z_step = [=](double step) { send([&](const auto& p) { return Lan::set_z_offset(p, m_status.z_offset + step); }); };
    auto* z_down = make_button(m_controls, "-0.025", [=] { z_step(-0.025); });
    auto* z_up   = make_button(m_controls, "+0.025", [=] { z_step(0.025); });
    tuning->Add(z_down);
    tuning->Add(z_up);
    m_updaters.push_back([=] {
        z_live->SetLabel(wxString::Format("%.3f mm", m_status.z_offset));
        z_down->Enable(m_status.can_pause());
        z_up->Enable(m_status.can_pause());
    });

    wxWrapSizer* switches = nullptr;
    if (m_status.light || caps.filtration || caps.clear_error)
        switches = add_group(_L("Accessories"), new wxWrapSizer(wxHORIZONTAL, wxREMOVE_LEADING_SPACES));
    auto add_switch = [&](const wxString& on, const wxString& off, std::function<bool()> state, std::function<void(bool)> apply) {
        auto* button = make_button(m_controls, on, [state, apply] { apply(!state()); });
        switches->Add(button, 0, wxRIGHT | wxBOTTOM, gap);
        m_updaters.push_back([=] { button->SetLabel(state() ? off : on); });
    };
    if (m_status.light)
        add_switch(_L("Turn light on"), _L("Turn light off"), [=] { return m_status.light.value_or(false); },
                   [=](bool on) { send([&](const auto& p) { return Lan::set_light(p, on); }); });
    if (caps.filtration) {
        auto internal = [=] { return m_status.internal_fan.value_or(false); };
        auto external = [=] { return m_status.external_fan.value_or(false); };
        add_switch(_L("Turn internal filtration on"), _L("Turn internal filtration off"), internal,
                   [=](bool on) { send([&](const auto& p) { return Lan::set_filtration(p, on, external()); }); });
        add_switch(_L("Turn external filtration on"), _L("Turn external filtration off"), external,
                   [=](bool on) { send([&](const auto& p) { return Lan::set_filtration(p, internal(), on); }); });
    }
    if (caps.clear_error) {
        auto* button = make_button(m_controls, _L("Clear error"), [=] {
            send([&](const auto& p) { return Lan::clear_error(p, m_status.error_code); });
        });
        switches->Add(button, 0, wxRIGHT | wxBOTTOM, gap);
        m_updaters.push_back([=] { button->Enable(!m_status.error_code.empty()); });
    }

    if (caps.motion) {
        auto* rows     = add_group(_L("Motion"), new wxBoxSizer(wxVERTICAL));
        auto  add_move = [&](wxSizer* row, const wxString& label, std::function<void()> action, std::function<bool()> allowed) {
            auto* button = make_button(m_controls, label, std::move(action));
            row->Add(button, 0, wxRIGHT | wxBOTTOM, gap);
            m_updaters.push_back([button, allowed] { button->Enable(allowed()); });
        };
        auto idle = [=] { return m_status.idle(); };
        auto hot  = [=] { return m_status.idle() && !m_status.nozzles.empty() && m_status.nozzles[0].current >= MIN_EXTRUDE_TEMP; };
        auto* first = new wxBoxSizer(wxHORIZONTAL);
        add_move(first, _L("Home all axes"), [=] { send([](const auto& p) { return Lan::home(p); }); }, idle);
        rows->Add(first);
        for (const char axis : {'x', 'y', 'z'}) {
            auto* row = new wxBoxSizer(wxHORIZONTAL);
            for (const int mm : {-10, -1, 1, 10})
                add_move(row, wxString::Format("%c %+d", wxChar(axis - 'a' + 'A'), mm),
                         [=] { send([&](const auto& p) { return Lan::move(p, axis, mm); }); }, idle);
            rows->Add(row);
        }
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        add_move(row, _L("Retract 10 mm"), [=] { send([](const auto& p) { return Lan::extrude(p, -10); }); }, hot);
        add_move(row, _L("Extrude 10 mm"), [=] { send([](const auto& p) { return Lan::extrude(p, 10); }); }, hot);
        rows->Add(row);
    }

    if (!m_status.slots.empty()) {
        auto* box  = add_group(_L("Material station"), new wxBoxSizer(wxVERTICAL));
        auto* grid = new wxFlexGridSizer(caps.slot_feed ? 5 : 3, gap, gap);
        for (size_t i = 0; i < m_status.slots.size(); ++i) {
            const int slot   = m_status.slots[i].slot_id;
            auto*     color  = new wxStaticBitmap(m_controls, wxID_ANY, swatch(this, m_status.slots[i].material_color));
            auto*     label  = new Label(m_controls, "");
            label->SetMinSize(FromDIP(wxSize(150, -1)));
            grid->Add(color, 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(label, 0, wxALIGN_CENTER_VERTICAL);
            m_updaters.push_back([=, shown = m_status.slots[i].material_color]() mutable {
                if (i >= m_status.slots.size())
                    return;
                const auto& s = m_status.slots[i];
                if (shown != s.material_color) {
                    shown = s.material_color;
                    color->SetBitmap(swatch(this, shown));
                }
                wxString text = wxString::Format("%d: ", slot) + (s.has_filament ? from_u8(s.material_name) : _L("Empty"));
                if (m_status.current_slot == slot)
                    text += " (" + _L("in use") + ")";
                label->SetLabel(text);
            });
            if (caps.slot_config)
                grid->Add(make_button(m_controls, _L("Edit"), [this, i] { CallAfter([this, i] { edit_slot(i); }); }));
            else
                grid->AddSpacer(0);
            if (caps.slot_feed)
                for (const auto action : {Lan::FeedAction::Load, Lan::FeedAction::Unload}) {
                    auto* button = make_button(m_controls, action == Lan::FeedAction::Load ? _L("Load") : _L("Unload"),
                                               [=] { send([&](const auto& p) { return Lan::feed_slot(p, slot, action); }); });
                    grid->Add(button);
                    m_updaters.push_back([=] {
                        button->Enable(m_status.idle() && !m_status.station_busy && i < m_status.slots.size() && m_status.slots[i].has_filament);
                    });
                }
        }
        box->Add(grid);
        if (caps.slot_feed) {
            auto* cancel = make_button(m_controls, _L("Cancel loading"), [=] {
                send([&](const auto& p) { return Lan::feed_slot(p, m_status.current_slot, Lan::FeedAction::Cancel); });
            });
            box->Add(cancel, 0, wxTOP, gap);
            m_updaters.push_back([=] { cancel->Enable(m_status.station_busy); });
        }
    }

    wxGetApp().UpdateDarkUIWin(m_controls);
    m_controls->Layout();
    m_scroll->FitInside();
    Layout();
}

void FlashforgeDevicePage::update_values()
{
    const bool has_printer = current() != nullptr;
    m_edit->Enable(has_printer);
    m_remove->Enable(has_printer);
    m_pause->Enable(m_online && (m_status.can_pause() || m_status.can_resume()));
    m_pause->SetLabel(m_status.can_resume() ? _L("Resume") : _L("Pause"));
    m_stop->Enable(m_online && m_status.job_active());
    m_clear_plate->Enable(m_online && m_status.needs_plate_clearing());
    m_print_file->Enable(m_online && m_status.idle() && m_file_list->GetSelection() != wxNOT_FOUND);
    const auto* printer = current();
    m_camera_button->Enable(m_camera != nullptr || (m_online && printer != nullptr && !Lan::camera_stream(*printer, m_status.camera_url).empty()));

    wxString summary, job;
    if (!has_printer)
        summary = _L("Add a FlashForge printer, or let OrcaSlicer find it on your network.");
    else if (m_online) {
        summary = from_u8(m_status.model_name.empty() ? m_status.name : m_status.model_name);
        if (!m_status.firmware.empty())
            summary += "\n" + _L("Firmware") + ": " + from_u8(m_status.firmware);
        if (m_status.door_open.value_or(false) && m_status.model != Lan::Model::Creator5)
            summary += "\n" + _L("The door is open.");
        if (!m_status.error_code.empty())
            summary += "\n" + _L("Error") + ": " + from_u8(m_status.error_code);
        if (!m_status.job_name.empty()) {
            job = from_u8(m_status.job_name) + wxString::Format("   %.0f %%", 100 * m_status.progress);
            if (m_status.layer_count > 0)
                job += "\n" + _L("Layer") + wxString::Format(": %d / %d", m_status.layer, m_status.layer_count);
            if (m_status.job_active())
                job += "\n" + _L("Time left") + ": " + duration(m_status.remaining_s);
        }
    }
    if (m_summary->GetLabel() != summary || m_job->GetLabel() != job) {
        m_summary->SetLabel(summary);
        m_job->SetLabel(job);
        m_scroll->Layout();
    }
    m_progress->SetValue(m_online ? int(std::lround(100 * m_status.progress)) : 0);
    if (m_online)
        for (const auto& update : m_updaters)
            update();
}

void FlashforgeDevicePage::set_message(const wxString& text, bool is_error)
{
    m_message->SetForegroundColour(StateColor::darkModeColorFor(is_error ? wxColour("#E14747") : wxColour("#6B6B6B")));
    if (m_message->GetLabel() != text)
        m_message->SetLabel(text);
    m_message->Refresh();
}

void FlashforgeDevicePage::toggle_camera()
{
    if (m_camera != nullptr) {
        stop_camera();
        update_values();
        return;
    }
    const auto* printer = current();
    if (printer == nullptr)
        return;
    const std::string url = Lan::camera_stream(*printer, m_status.camera_url);
    if (url.empty())
        return;
    m_camera = WebView::CreateWebView(m_camera_panel, from_u8(url));
    if (m_camera == nullptr)
        return;
    m_camera_panel->GetSizer()->Add(m_camera, 1, wxEXPAND);
    m_camera_panel->Show();
    m_camera_button->SetLabel(_L("Hide camera"));
    m_scroll->Layout();
    m_scroll->FitInside();
}

// Destroyed rather than hidden: the stream would go on, and printers serve only a few viewers.
void FlashforgeDevicePage::stop_camera()
{
    if (m_camera == nullptr)
        return;
    m_camera->Destroy();
    m_camera = nullptr;
    m_camera_panel->Hide();
    m_camera_button->SetLabel(_L("Show camera"));
    m_scroll->Layout();
    m_scroll->FitInside();
}

void FlashforgeDevicePage::edit_slot(size_t index)
{
    const auto* printer = current();
    if (printer == nullptr || index >= m_status.slots.size())
        return;
    const Lan::Printer           target     = *printer;
    const FlashforgeMaterialSlot slot       = m_status.slots[index];
    const auto&                  colors     = Lan::slot_colors(m_status.model);
    const auto&                  materials  = Lan::slot_materials();
    const unsigned               generation = m_generation;

    FormDialog dlg(this, wxString::Format(_L("Slot %d"), slot.slot_id));
    ComboBox*  material = dlg.add_choice(_L("Material"));
    ComboBox*  color    = dlg.add_choice(_L("Color"));
    for (const std::string& name : materials)
        material->Append(from_u8(name));
    int nearest = 0;
    for (size_t i = 0; i < colors.size(); ++i) {
        color->Append(from_u8(colors[i]), swatch(this, colors[i]));
        if (color_distance(colors[i], slot.material_color) < color_distance(colors[nearest], slot.material_color))
            nearest = int(i);
    }
    const auto it = std::find(materials.begin(), materials.end(), slot.material_name);
    material->SetSelection(it == materials.end() ? 0 : int(it - materials.begin()));
    color->SetSelection(nearest);
    if (!dlg.run() || generation != m_generation)
        return;
    control(Lan::set_slot(target, slot.slot_id, materials[std::max(0, material->GetSelection())], colors[std::max(0, color->GetSelection())]));
}

}} // namespace Slic3r::GUI
