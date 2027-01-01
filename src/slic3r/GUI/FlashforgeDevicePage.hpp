#ifndef slic3r_GUI_FlashforgeDevicePage_hpp_
#define slic3r_GUI_FlashforgeDevicePage_hpp_

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <wx/panel.h>
#include <wx/scrolwin.h>
#include <wx/timer.h>

#include "Lazy.hpp"
#include "slic3r/Utils/FlashforgeLan.hpp"

class Button;
class ComboBox;
class Label;
class wxBoxSizer;
class wxWebView;

namespace Slic3r { namespace GUI {

class FlashforgeFileList;

// Monitors and controls FlashForge printers in LAN mode. Keeps its own list of printers, so it does
// not depend on the selected printer preset; a preset's printer is added when the page is shown.
class FlashforgeDevicePage : public wxPanel, public LazyInstance<FlashforgeDevicePage>
{
public:
    explicit FlashforgeDevicePage(wxWindow* parent);

    bool Show(bool show = true) override;

private:
    using ReplyFn = std::function<void(const std::string& reply)>;

    // Printers
    void load_printers();
    void save_printers();
    void import_preset_printer();
    void fill_printer_list();
    void select_printer(const std::string& serial_number);
    const FlashforgeLan::Printer* current() const;
    void edit_printer(bool add, FlashforgeLan::Printer printer);
    void remove_printer();
    void discover();

    // Requests. Replies for a printer that is no longer selected are dropped.
    void request(const std::string& path, const std::string& body, ReplyFn done, std::function<void(const std::string&)> failed);
    void control(const std::string& body);
    void poll();
    void refresh_files();
    void print_selected_file();

    // Controls that depend on the model are rebuilt when it, or its number of nozzles or slots, changes.
    void rebuild_controls();
    void update_values();
    void set_message(const wxString& text, bool is_error);
    void toggle_camera();
    void stop_camera();
    void edit_slot(size_t index);
    void ask_temperature(const wxString& name, int max, const std::function<void(int)>& apply);

    std::vector<FlashforgeLan::Printer> m_printers;
    std::string                         m_serial;       // selected printer
    FlashforgeLan::Status               m_status;
    bool                                m_online{false};
    bool                                m_polling{false};
    int                                 m_failed_polls{0};
    bool                                m_discovering{false};
    std::vector<FlashforgeLan::File>    m_files;
    std::string                         m_layout_key;
    std::shared_ptr<int>                m_alive{std::make_shared<int>(0)};
    unsigned                            m_generation{0}; // counts printer selections
    wxLongLong                          m_start_until{0}; // a print was started and must show up by then
    wxTimer                             m_timer;

    ComboBox*         m_printer_list{nullptr};
    Button*           m_find{nullptr};
    Button*           m_edit{nullptr};
    Button*           m_remove{nullptr};
    wxWindow*         m_chip{nullptr};    // state or error
    wxWindow*         m_welcome{nullptr}; // shown without a printer
    wxBoxSizer*       m_columns{nullptr};
    wxWindow*         m_camera_card{nullptr};
    Label*            m_percent{nullptr};
    wxScrolledWindow* m_scroll{nullptr};
    Label*            m_summary{nullptr};
    wxPanel*          m_camera_panel{nullptr};
    Button*           m_camera_button{nullptr};
    wxWebView*        m_camera{nullptr};
    Label*            m_job{nullptr};
    wxWindow*         m_progress{nullptr};
    Button*           m_pause{nullptr};
    Button*           m_stop{nullptr};
    Button*           m_clear_plate{nullptr};
    FlashforgeFileList* m_file_list{nullptr};
    Button*           m_print_file{nullptr};
    wxPanel*          m_controls{nullptr};
    // Refresh one value label or button each, filled by rebuild_controls().
    std::vector<std::function<void()>> m_updaters;
};

}} // namespace Slic3r::GUI

#endif
