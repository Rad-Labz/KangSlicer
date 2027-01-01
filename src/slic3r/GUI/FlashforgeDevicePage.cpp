#include "FlashforgeDevicePage.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <thread>

#include <boost/algorithm/string.hpp>
#include <wx/dcbuffer.h>
#include <wx/dcgraph.h>
#include <wx/dcmemory.h>
#include <wx/gbsizer.h>
#include <wx/graphics.h>
#include <wx/sizer.h>
#include <wx/statbmp.h>
#include <wx/time.h>
#include <wx/vlbox.h>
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
#include "Widgets/StateColor.hpp"
#include "Widgets/StaticBox.hpp"
#include "Widgets/TextInput.hpp"
#include "Widgets/WebView.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "wxExtensions.hpp"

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
    button->SetStyle(style, ButtonType::Choice);
    button->SetMinSize(parent->FromDIP(wxSize(44, 32)));
    button->Bind(wxEVT_BUTTON, [action = std::move(action)](wxCommandEvent&) { action(); });
    return button;
}

// Colours by their light mode value; StateColor maps them in dark mode.
constexpr const char* CARD   = "#F1F1F1";
constexpr const char* TRACK  = "#DFDFDF";
constexpr const char* TEXT   = "#262E30";
constexpr const char* DIMMED = "#6B6A6A";
constexpr const char* ACCENT = "#FF2D9B";
constexpr const char* ALERT  = "#E14747";

wxColour themed(const char* color) { return StateColor::darkModeColorFor(wxColour(color)); }

// A rounded card. Its contents are children of the card and go into `body`.
class Card : public StaticBox
{
public:
    Card(wxWindow* parent, const wxString& title) : StaticBox(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL)
    {
        SetCardStyle();
        body      = new wxBoxSizer(wxVERTICAL);
        auto* top = new wxBoxSizer(wxVERTICAL);
        header    = new wxBoxSizer(wxHORIZONTAL);
        if (!title.empty())
            header->Add(new Label(this, Label::Head_16, title), 1, wxALIGN_CENTER_VERTICAL);
        top->Add(header, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
        top->Add(body, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(18));
        top->AddSpacer(FromDIP(18)); // stays when everything in the body is hidden
        SetSizer(top);
    }

    wxBoxSizer* header;
    wxBoxSizer* body;
};

// Base of the controls drawn here.
class Painted : public wxWindow
{
public:
    Painted(wxWindow* parent, const wxSize& size) : wxWindow(parent, wxID_ANY, wxDefaultPosition, size, wxBORDER_NONE | wxFULL_REPAINT_ON_RESIZE)
    {
        SetMinSize(size);
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            wxAutoBufferedPaintDC buffer(this);
            buffer.SetBackground(wxBrush(themed(backdrop)));
            buffer.Clear();
            wxGCDC dc(buffer);
            draw(dc, GetClientSize());
        });
    }

    const char* backdrop{CARD};

protected:
    virtual void draw(wxGCDC& dc, const wxSize& size) = 0;

    static void text(wxDC& dc, const wxString& label, const wxFont& font, const char* color, const wxRect& rect, int align = wxALIGN_CENTER)
    {
        dc.SetFont(font);
        dc.SetTextForeground(themed(color));
        dc.DrawLabel(wxControl::Ellipsize(label, dc, wxELLIPSIZE_END, rect.width), rect, align);
    }

    static void pill(wxDC& dc, const wxRect& rect, const wxColour& color)
    {
        dc.SetPen(*wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(color));
        dc.DrawRoundedRectangle(rect, std::min(rect.width, rect.height) / 2.);
    }
};

// The printer's state beside its name.
class StatusChip : public Painted
{
public:
    explicit StatusChip(wxWindow* parent) : Painted(parent, parent->FromDIP(wxSize(10, 30))) { backdrop = "#FFFFFF"; }

    void set(const wxString& label, const char* color)
    {
        if (label == m_label && color == m_color)
            return;
        m_label = label;
        m_color = color;
        int width = 0;
        GetTextExtent(label, &width, nullptr, nullptr, nullptr, &Label::Head_14);
        SetMinSize(wxSize(label.empty() ? 0 : std::min(width + FromDIP(48), FromDIP(560)), FromDIP(30)));
        SetToolTip(label);
        GetParent()->Layout();
        Refresh();
    }

protected:
    void draw(wxGCDC& dc, const wxSize& size) override
    {
        if (m_label.empty())
            return;
        pill(dc, wxRect(size), themed(CARD));
        const int dot = FromDIP(5);
        dc.SetBrush(wxBrush(themed(m_color)));
        dc.DrawCircle(FromDIP(17), size.y / 2, dot);
        text(dc, m_label, Label::Head_14, TEXT, wxRect(FromDIP(30), 0, size.x - FromDIP(40), size.y), wxALIGN_LEFT | wxALIGN_CENTER_VERTICAL);
    }

private:
    wxString    m_label;
    const char* m_color{DIMMED};
};

class JobBar : public Painted
{
public:
    explicit JobBar(wxWindow* parent) : Painted(parent, parent->FromDIP(wxSize(200, 14))) {}

    void set(double part)
    {
        part = std::clamp(part, 0., 1.);
        if (part != m_part) {
            m_part = part;
            Refresh();
        }
    }

protected:
    void draw(wxGCDC& dc, const wxSize& size) override
    {
        pill(dc, wxRect(size), themed(TRACK));
        if (m_part > 0)
            pill(dc, wxRect(0, 0, std::max(size.y, int(size.x * m_part)), size.y), themed(ACCENT));
    }

private:
    double m_part{0};
};

// A heater as a ring; a click asks for a new target.
class HeaterDial : public Painted
{
public:
    HeaterDial(wxWindow* parent, const wxString& name, int max, std::function<void()> action)
        : Painted(parent, parent->FromDIP(wxSize(98, 124))), m_name(name), m_max(max)
    {
        SetCursor(wxCursor(wxCURSOR_HAND));
        SetToolTip(_L("Click to set the temperature"));
        Bind(wxEVT_LEFT_UP, [action = std::move(action)](wxMouseEvent&) { action(); });
        Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent&) { m_hovered = true; Refresh(); });
        Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent&) { m_hovered = false; Refresh(); });
    }

    void set(const Lan::Heater& heater)
    {
        if (heater.current == m_heater.current && heater.target == m_heater.target)
            return;
        m_heater = heater;
        Refresh();
    }

protected:
    void draw(wxGCDC& dc, const wxSize& size) override
    {
        const int    ring = FromDIP(8), side = std::min(size.x, size.y - FromDIP(24)) - ring - FromDIP(2);
        const double x = size.x / 2., y = FromDIP(1) + (side + ring) / 2., radius = side / 2.;
        auto*        gc  = dc.GetGraphicsContext();
        auto         arc = [&](double part, const char* color) {
            wxGraphicsPath path = gc->CreatePath();
            path.AddArc(x, y, radius, -M_PI / 2, -M_PI / 2 + 2 * M_PI * part, true);
            gc->SetPen(wxPen(themed(color), ring));
            gc->StrokePath(path);
        };
        arc(.9999, m_hovered ? "#D4D4D4" : TRACK);
        const double part = std::clamp(m_heater.current / std::max(1, m_max), 0., .9999);
        if (part > .005)
            arc(part, m_heater.target > 0 ? ACCENT : "#ACACAC");
        const int half = FromDIP(13);
        text(dc, wxString::Format(wxString::FromUTF8("%.0f°"), m_heater.current), Label::Head_18, TEXT, wxRect(0, int(y) - half - FromDIP(6), size.x, 2 * half));
        text(dc, m_heater.target > 0 ? wxString::Format(wxString::FromUTF8("→ %.0f°"), m_heater.target) : _L("Off"), Label::Body_12,
             m_heater.target > 0 ? ACCENT : DIMMED, wxRect(0, int(y) + FromDIP(8), size.x, FromDIP(16)));
        text(dc, m_name, Label::Body_13, TEXT, wxRect(0, size.y - FromDIP(20), size.x, FromDIP(20)));
    }

private:
    wxString    m_name;
    int         m_max;
    Lan::Heater m_heater;
    bool        m_hovered{false};
};

// Sends its value when it is released, never while it is dragged.
class PillSlider : public Painted
{
public:
    PillSlider(wxWindow* parent, const wxString& name, int min, int max, std::function<void(int)> apply)
        : Painted(parent, parent->FromDIP(wxSize(220, 50))), m_name(name), m_min(min), m_max(max), m_value(min), m_apply(std::move(apply))
    {
        SetCursor(wxCursor(wxCURSOR_HAND));
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& evt) {
            m_before = m_value;
            CaptureMouse();
            follow(evt.GetX());
        });
        Bind(wxEVT_MOTION, [this](wxMouseEvent& evt) {
            if (HasCapture())
                follow(evt.GetX());
        });
        Bind(wxEVT_LEFT_UP, [this](wxMouseEvent&) {
            if (!HasCapture())
                return;
            ReleaseMouse();
            if (m_value == m_before)
                return;
            m_sent_at = wxGetUTCTimeMillis();
            m_apply(m_value);
        });
        Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&) {
            m_value = m_before;
            Refresh();
        });
    }

    ~PillSlider() override
    {
        if (HasCapture())
            ReleaseMouse();
    }

    // Shows `note` in place of the value, such as when the value means nothing. Empty: the value.
    void set_note(const wxString& note)
    {
        if (note == m_note)
            return;
        m_note = note;
        Refresh();
    }

    // The printer reports the old value for a moment after a change.
    void set(int value)
    {
        if (HasCapture() || value == m_value || wxGetUTCTimeMillis() - m_sent_at < 5000)
            return;
        m_value = value;
        Refresh();
    }

protected:
    void draw(wxGCDC& dc, const wxSize& size) override
    {
        const wxRect line(0, 0, size.x, FromDIP(22));
        text(dc, m_name, Label::Body_14, TEXT, line, wxALIGN_LEFT | wxALIGN_CENTER_VERTICAL);
        text(dc, m_note.empty() || HasCapture() ? wxString::Format("%d %%", m_value) : m_note, Label::Head_14, m_note.empty() || HasCapture() ? ACCENT : DIMMED, line, wxALIGN_RIGHT | wxALIGN_CENTER_VERTICAL);
        const int    knob = FromDIP(9), y = size.y - knob - FromDIP(3), bar = FromDIP(8);
        const double part = std::clamp(double(m_value - m_min) / (m_max - m_min), 0., 1.);
        const int    x    = knob + int(part * (size.x - 2 * knob));
        pill(dc, wxRect(0, y - bar / 2, size.x, bar), themed(TRACK));
        pill(dc, wxRect(0, y - bar / 2, std::max(x, bar), bar), themed(ACCENT));
        dc.SetBrush(*wxWHITE_BRUSH);
        dc.SetPen(wxPen(themed(ACCENT), FromDIP(3)));
        dc.DrawCircle(x, y, knob - FromDIP(1));
    }

private:
    void follow(int x)
    {
        const int    knob = FromDIP(9);
        const double part = std::clamp(double(x - knob) / std::max(1, GetClientSize().x - 2 * knob), 0., 1.);
        const int value = std::clamp(int(std::lround((m_min + part * (m_max - m_min)) / 5)) * 5, m_min, m_max);
        if (value != m_value) {
            m_value = value;
            Refresh();
        }
    }

    wxString                 m_name, m_note;
    int                      m_min, m_max, m_value, m_before{0};
    std::function<void(int)> m_apply;
    wxLongLong               m_sent_at{0};
};

// A filament slot in its real colour; the one in use has a neon outline.
class SlotBubble : public Painted
{
public:
    SlotBubble(wxWindow* parent, std::function<void()> action) : Painted(parent, parent->FromDIP(wxSize(98, 104)))
    {
        if (!action)
            return;
        SetCursor(wxCursor(wxCURSOR_HAND));
        SetToolTip(_L("Click to set the material and colour"));
        Bind(wxEVT_LEFT_UP, [action = std::move(action)](wxMouseEvent&) { action(); });
    }

    void set(const FlashforgeMaterialSlot& slot, bool in_use)
    {
        const wxString name = wxString::Format("%d  ", slot.slot_id) + (slot.has_filament ? from_u8(slot.material_name) : _L("Empty"));
        if (name == m_name && slot.material_color == m_color && in_use == m_in_use)
            return;
        m_name   = name;
        m_color  = slot.material_color;
        m_loaded = slot.has_filament;
        m_in_use = in_use;
        Refresh();
    }

protected:
    void draw(wxGCDC& dc, const wxSize& size) override
    {
        wxRect box(size);
        box.Deflate(FromDIP(2));
        dc.SetPen(wxPen(themed(m_in_use ? ACCENT : "#DBDBDB"), FromDIP(m_in_use ? 2 : 1)));
        dc.SetBrush(wxBrush(themed(m_in_use ? "#FFE6F3" : TRACK)));
        dc.DrawRoundedRectangle(box, FromDIP(20));
        const wxColour fill(from_u8(m_color));
        const wxPoint  center(size.x / 2, FromDIP(40));
        if (m_loaded && fill.IsOk()) {
            dc.SetPen(wxPen(themed("#ACACAC"), FromDIP(2)));
            dc.SetBrush(wxBrush(fill));
        } else {
            dc.SetPen(wxPen(themed("#ACACAC"), FromDIP(2), wxPENSTYLE_SHORT_DASH));
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
        }
        dc.DrawCircle(center, FromDIP(24));
        text(dc, m_name, Label::Head_13, m_loaded ? TEXT : DIMMED, wxRect(FromDIP(6), size.y - FromDIP(32), size.x - FromDIP(12), FromDIP(22)));
    }

private:
    wxString    m_name;
    std::string m_color;
    bool        m_loaded{false}, m_in_use{false};
};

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
        // Enter confirms from a text field only: elsewhere it may be meant for Cancel.
        input->GetTextCtrl()->Bind(wxEVT_KEY_DOWN, [this](wxKeyEvent& evt) {
            if (evt.GetKeyCode() == WXK_RETURN || evt.GetKeyCode() == WXK_NUMPAD_ENTER)
                EndModal(wxID_OK);
            else
                evt.Skip();
        });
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

// The files stored on the printer.
class FlashforgeFileList : public wxVListBox
{
public:
    explicit FlashforgeFileList(wxWindow* parent) : wxVListBox(parent, wxID_ANY, wxDefaultPosition, parent->FromDIP(wxSize(300, 176)), wxBORDER_NONE)
    {
        SetMinSize(FromDIP(wxSize(300, 176)));
        SetBackgroundColour(wxColour(CARD));
    }

    void set(std::vector<std::pair<wxString, wxString>> rows)
    {
        m_rows = std::move(rows);
        SetItemCount(m_rows.size());
        SetSelection(wxNOT_FOUND);
        Refresh();
    }

protected:
    wxCoord OnMeasureItem(size_t) const override { return FromDIP(40); }

    void OnDrawBackground(wxDC& dc, const wxRect& rect, size_t n) const override
    {
        wxRect row(rect);
        row.Deflate(FromDIP(2));
        dc.SetPen(IsSelected(n) ? wxPen(themed(ACCENT), FromDIP(1)) : *wxTRANSPARENT_PEN);
        dc.SetBrush(wxBrush(themed(IsSelected(n) ? "#FFE6F3" : TRACK)));
        dc.DrawRoundedRectangle(row, FromDIP(14));
    }

    void OnDrawItem(wxDC& dc, const wxRect& rect, size_t n) const override
    {
        if (n >= m_rows.size())
            return;
        wxRect row(rect);
        row.Deflate(FromDIP(16), 0);
        dc.SetFont(Label::Body_12);
        dc.SetTextForeground(themed(DIMMED));
        dc.DrawLabel(m_rows[n].second, row, wxALIGN_RIGHT | wxALIGN_CENTER_VERTICAL);
        row.width -= dc.GetTextExtent(m_rows[n].second).x + FromDIP(12);
        dc.SetFont(Label::Body_14);
        dc.SetTextForeground(themed(TEXT));
        dc.DrawLabel(wxControl::Ellipsize(m_rows[n].first, dc, wxELLIPSIZE_MIDDLE, std::max(0, row.width)), row, wxALIGN_LEFT | wxALIGN_CENTER_VERTICAL);
    }

private:
    std::vector<std::pair<wxString, wxString>> m_rows;
};

FlashforgeDevicePage::FlashforgeDevicePage(wxWindow* parent) : wxPanel(parent), m_timer(this)
{
    SetBackgroundColour(*wxWHITE);
    const int gap = FromDIP(8);

    auto* bar      = new wxBoxSizer(wxHORIZONTAL);
    m_printer_list = new ComboBox(this, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(280, 34)), 0, nullptr, wxCB_READONLY);
    m_printer_list->SetCornerRadius(FromDIP(17));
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
    m_chip = new StatusChip(this);
    bar->Add(m_printer_list, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    bar->Add(m_chip, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    bar->AddStretchSpacer();
    for (Button* button : {m_find, add, m_edit, m_remove})
        bar->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, gap);

    m_scroll = new wxScrolledWindow(this);
    m_scroll->SetScrollRate(0, FromDIP(15));
    m_scroll->SetBackgroundColour(*wxWHITE);

    // Shown until there is a printer.
    m_welcome     = new Card(m_scroll, "");
    auto* welcome = static_cast<Card*>(m_welcome)->body;
    welcome->Add(new wxStaticBitmap(m_welcome, wxID_ANY, create_scaled_bitmap("OrcaSlicer", m_welcome, 160)), 0, wxALIGN_CENTER | wxTOP, 3 * gap);
    welcome->Add(new Label(m_welcome, Label::Head_24, _L("Add your first FlashForge printer")), 0, wxALIGN_CENTER | wxTOP, 2 * gap);
    welcome->Add(new Label(m_welcome, Label::Body_14, _L("Turn on LAN mode in the printer's network settings. The printer then shows its access code.")), 0, wxALIGN_CENTER | wxALL, gap);
    auto* welcome_buttons = new wxBoxSizer(wxHORIZONTAL);
    welcome_buttons->Add(make_button(m_welcome, _L("Find printers"), [this] { discover(); }, ButtonStyle::Confirm), 0, wxRIGHT, gap);
    welcome_buttons->Add(make_button(m_welcome, _L("Add"), [this] { edit_printer(true, {}); }));
    welcome->Add(welcome_buttons, 0, wxALIGN_CENTER | wxTOP | wxBOTTOM, 2 * gap);

    // Left: the camera, the job and the files. Right: the model's controls.
    auto* left = new wxBoxSizer(wxVERTICAL);

    auto* camera    = new Card(m_scroll, _L("Camera"));
    m_camera_card   = camera;
    m_camera_button = make_button(camera, _L("Show camera"), [this] { toggle_camera(); });
    camera->header->Add(m_camera_button, 0, wxALIGN_CENTER_VERTICAL);
    m_camera_panel = new wxPanel(camera, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(400, 300)));
    m_camera_panel->SetMinSize(FromDIP(wxSize(400, 300)));
    m_camera_panel->SetBackgroundColour(wxColour(CARD));
    m_camera_panel->SetSizer(new wxBoxSizer(wxVERTICAL));
    m_camera_panel->Hide();
    camera->body->Add(m_camera_panel, 1, wxEXPAND);
    left->Add(camera, 0, wxEXPAND | wxBOTTOM, 2 * gap);

    auto* job  = new Card(m_scroll, _L("Current print"));
    m_percent  = new Label(job, Label::Head_24, "");
    job->header->Add(m_percent, 0, wxALIGN_CENTER_VERTICAL);
    m_job      = new Label(job, Label::Head_14, "");
    m_progress = new JobBar(job);
    m_summary  = new Label(job, Label::Body_13, "");
    m_pause    = make_button(job, _L("Pause"), [this] {
        if (const auto* printer = current())
            control(Lan::job(*printer, m_status.can_resume() ? Lan::JobAction::Resume : Lan::JobAction::Pause));
    });
    m_stop = make_button(job, _L("Stop"), [this] {
        const auto* printer = current();
        if (printer == nullptr)
            return;
        const std::string body = Lan::job(*printer, Lan::JobAction::Cancel);
        const unsigned generation = m_generation;
        MessageDialog dlg(this, _L("Stop the print? It cannot be resumed."), _L("Stop"), wxYES_NO | wxICON_WARNING);
        if (dlg.ShowModal() == wxID_YES && generation == m_generation)
            control(body);
    }, ButtonStyle::Alert);
    m_clear_plate = make_button(job, _L("Plate is empty"), [this] {
        if (const auto* printer = current())
            control(Lan::clear_platform(*printer));
    });
    m_clear_plate->SetToolTip(_L("Confirms that the finished print was removed, so the printer accepts the next one."));
    auto* job_buttons = new wxBoxSizer(wxHORIZONTAL);
    for (Button* button : {m_pause, m_stop, m_clear_plate})
        job_buttons->Add(button, 0, wxRIGHT, gap);
    job->body->Add(m_job, 0, wxEXPAND);
    job->body->Add(m_progress, 0, wxEXPAND | wxTOP | wxBOTTOM, gap);
    job->body->Add(m_summary, 0, wxEXPAND | wxBOTTOM, 2 * gap);
    job->body->Add(job_buttons);
    left->Add(job, 0, wxEXPAND | wxBOTTOM, 2 * gap);

    auto* files  = new Card(m_scroll, _L("Files on the printer"));
    m_print_file = make_button(files, _L("Print"), [this] { print_selected_file(); }, ButtonStyle::Confirm);
    files->header->Add(m_print_file, 0, wxRIGHT, gap);
    files->header->Add(make_button(files, _L("Refresh"), [this] { refresh_files(); }));
    m_file_list = new FlashforgeFileList(files);
    m_file_list->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { update_values(); });
    files->body->Add(m_file_list, 1, wxEXPAND);
    left->Add(files, 0, wxEXPAND);

    m_controls = new wxPanel(m_scroll);
    m_controls->SetBackgroundColour(*wxWHITE);
    m_controls->SetSizer(new wxBoxSizer(wxVERTICAL));

    m_columns = new wxBoxSizer(wxHORIZONTAL);
    m_columns->Add(left, 1, wxEXPAND | wxRIGHT, 2 * gap);
    m_columns->Add(m_controls, 1, wxEXPAND);
    auto* content = new wxBoxSizer(wxVERTICAL);
    content->Add(m_welcome, 1, wxEXPAND);
    content->Add(m_columns, 1, wxEXPAND);
    m_scroll->SetSizer(content);

    auto* top = new wxBoxSizer(wxVERTICAL);
    top->Add(bar, 0, wxEXPAND | wxALL, 2 * gap);
    top->Add(m_scroll, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 2 * gap);
    SetSizer(top);

    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { poll(); }, m_timer.GetId());

    load_printers();
    fill_printer_list();
    rebuild_controls();
    update_values();
    wxGetApp().UpdateDarkUIWin(this);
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
        m_start_until = 0;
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
    m_start_until  = 0;
    m_files.clear();
    m_file_list->set({});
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
                if (!m_status.waiting())
                    m_start_until = 0;
                const bool no_start = m_start_until != 0 && wxGetUTCTimeMillis() > m_start_until;
                if (no_start)
                    m_start_until = 0;
                set_message(m_start_until != 0 ? _L("Starting...") : state_text(m_status.state), m_status.state == "error");
                rebuild_controls();
                update_values();
                if (no_start)
                    show_error(this, from_u8(Lan::not_started(m_status)));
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
                std::vector<std::pair<wxString, wxString>> rows;
                for (const Lan::File& file : m_files) {
                    wxString details;
                    if (file.printing_time_s > 0)
                        details = duration(file.printing_time_s);
                    if (file.filament_g > 0)
                        details += wxString::Format("   %.1f g", file.filament_g);
                    rows.emplace_back(from_u8(file.name), details);
                }
                m_file_list->set(std::move(rows));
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
    level->SetValue(true);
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
    for (const Lan::FileTool& tool : file.tools)
        if (map_slots && tool.slot_id > 0 && std::none_of(loaded.begin(), loaded.end(), [&](const auto& slot) { return slot.slot_id == tool.slot_id; }))
            note += "\n\n" + wxString::Format(_L("Filament %d was meant for slot %d, which is empty. Check the slot chosen for it below."), tool.tool_id + 1, tool.slot_id);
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
                if (Lan::check_reply(reply, error))
                    m_start_until = wxGetUTCTimeMillis() + 1000 * Lan::START_TIMEOUT_S;
                else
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
    auto add_card = [&](const wxString& title) {
        auto* card = new Card(m_controls, title);
        sizer->Add(card, 0, wxEXPAND | wxBOTTOM, 2 * gap);
        return card;
    };

    auto* heaters = add_card(_L("Temperatures"));
    auto* dials   = new wxWrapSizer(wxHORIZONTAL, wxREMOVE_LEADING_SPACES);
    heaters->body->Add(dials, 0, wxEXPAND);
    auto add_dial = [&](const wxString& name, int max, std::function<Lan::Heater()> value, std::function<void(int)> apply) {
        // Deferred, as every dialog opened from here: a poll during the dialog may rebuild the
        // controls and destroy the one whose event is being handled.
        auto* dial = new HeaterDial(heaters, name, max, [=] { CallAfter([=] { ask_temperature(name, max, apply); }); });
        dials->Add(dial, 0, wxRIGHT | wxBOTTOM, gap);
        m_updaters.push_back([=] { dial->set(value()); });
    };
    for (size_t i = 0; i < m_status.nozzles.size(); ++i)
        add_dial(m_status.nozzles.size() == 1 ? _L("Nozzle") : wxString::Format(_L("Nozzle %d"), int(i) + 1), caps.max_nozzle_temp,
                 [=] { return i < m_status.nozzles.size() ? m_status.nozzles[i] : Lan::Heater{}; },
                 [=](int v) { send([&](const auto& p) { return Lan::set_nozzle(p, model, i, v); }); });
    add_dial(_L("Bed"), caps.max_bed_temp, [=] { return m_status.bed; },
             [=](int v) { send([&](const auto& p) { return Lan::set_bed(p, model, v); }); });
    if (caps.max_chamber_temp > 0)
        add_dial(_L("Chamber"), caps.max_chamber_temp, [=] { return m_status.chamber.value_or(Lan::Heater{}); },
                 [=](int v) { send([&](const auto& p) { return Lan::set_chamber(p, model, v); }); });

    if (!m_status.slots.empty()) {
        auto* station = add_card(_L("Filament slots"));
        auto* row     = new wxWrapSizer(wxHORIZONTAL, wxREMOVE_LEADING_SPACES);
        station->body->Add(row, 0, wxEXPAND);
        for (size_t i = 0; i < m_status.slots.size(); ++i) {
            const int             slot = m_status.slots[i].slot_id;
            std::function<void()> edit;
            if (caps.slot_config)
                edit = [this, i] { CallAfter([this, i] { edit_slot(i); }); };
            auto* column = new wxBoxSizer(wxVERTICAL);
            auto* bubble = new SlotBubble(station, std::move(edit));
            column->Add(bubble, 0, wxEXPAND);
            m_updaters.push_back([=] {
                if (i < m_status.slots.size())
                    bubble->set(m_status.slots[i], m_status.current_slot == slot);
            });
            if (caps.slot_feed)
                for (const auto action : {Lan::FeedAction::Load, Lan::FeedAction::Unload}) {
                    auto* button = make_button(station, action == Lan::FeedAction::Load ? _L("Load") : _L("Unload"),
                                               [=] { send([&](const auto& p) { return Lan::feed_slot(p, slot, action); }); });
                    column->Add(button, 0, wxEXPAND | wxTOP, gap / 2);
                    m_updaters.push_back([=] {
                        button->Enable(m_status.idle() && !m_status.station_busy && i < m_status.slots.size() && m_status.slots[i].has_filament);
                    });
                }
            row->Add(column, 0, wxRIGHT | wxBOTTOM, gap);
        }
        if (caps.slot_feed) {
            auto* cancel = make_button(station, _L("Cancel loading"), [=] {
                send([&](const auto& p) { return Lan::feed_slot(p, m_status.current_slot, Lan::FeedAction::Cancel); });
            });
            station->body->Add(cancel, 0, wxTOP, gap);
            m_updaters.push_back([=] { cancel->Enable(m_status.station_busy); });
        }
    }

    auto* tuning     = add_card(_L("Controls"));
    // An idle printer reports 0 for all of these. That is no setting: the sliced file brings its own.
    auto  add_slider = [&](const wxString& name, int min, int max, bool only_printing, std::function<int()> value, std::function<void(int)> apply) {
        auto* slider = new PillSlider(tuning, name, min, max, std::move(apply));
        tuning->body->Add(slider, 0, wxEXPAND | wxBOTTOM, gap);
        m_updaters.push_back([=] {
            const bool active = m_status.job_active();
            slider->set(value());
            slider->set_note(active ? wxString() : only_printing ? _L("Set by the file") : value() == 0 ? _L("Off") : wxString());
            slider->Enable(active || !only_printing);
        });
    };
    auto fan = [caps](int value) { return int(std::lround(100. * value / caps.fan_scale)); };
    add_slider(_L("Speed"), 10, 150, true, [=] { return m_status.speed_percent; }, [=](int v) { send([&](const auto& p) { return Lan::set_speed(p, v); }); });
    add_slider(_L("Part cooling fan"), 0, 100, false, [=] { return fan(m_status.cooling_fan); },
               [=](int v) { send([&](const auto& p) { return Lan::set_cooling_fan(p, model, v); }); });
    if (caps.chamber_fan)
        add_slider(_L("Chamber fan"), 0, 100, false, [=] { return fan(m_status.chamber_fan); },
                   [=](int v) { send([&](const auto& p) { return Lan::set_chamber_fan(p, model, v); }); });

    // Z offset in steps, so that no mistyped number drives the nozzle into the plate.
    auto* z_row  = new wxBoxSizer(wxHORIZONTAL);
    auto* z_live = new Label(tuning, Label::Head_14, "");
    z_live->SetMinSize(FromDIP(wxSize(80, -1)));
    auto  z_step = [=](double step) { send([&](const auto& p) { return Lan::set_z_offset(p, m_status.z_offset + step); }); };
    auto* z_down = make_button(tuning, wxString::FromUTF8("−0.025"), [=] { z_step(-0.025); });
    auto* z_up   = make_button(tuning, "+0.025", [=] { z_step(0.025); });
    z_row->Add(new Label(tuning, _L("Z offset")), 1, wxALIGN_CENTER_VERTICAL);
    z_row->Add(z_live, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    z_row->Add(z_down, 0, wxRIGHT, gap);
    z_row->Add(z_up);
    tuning->body->Add(z_row, 0, wxEXPAND | wxTOP | wxBOTTOM, gap);
    m_updaters.push_back([=] {
        const wxString z = m_status.job_active() || m_status.z_offset != 0 ? wxString::Format("%.3f mm", m_status.z_offset) : _L("Adjust while printing");
        if (z_live->GetLabel() != z) {
            z_live->SetLabel(z);
            tuning->Layout();
        }
        z_down->Enable(m_status.can_pause());
        z_up->Enable(m_status.can_pause());
    });

    auto* switches = new wxWrapSizer(wxHORIZONTAL, wxREMOVE_LEADING_SPACES);
    tuning->body->Add(switches, 0, wxEXPAND | wxTOP, gap);
    // Pink while the thing is on.
    auto add_switch = [&](const wxString& name, std::function<bool()> state, std::function<void(bool)> apply) {
        auto* button = make_button(tuning, name, [state, apply] { apply(!state()); });
        switches->Add(button, 0, wxRIGHT | wxBOTTOM, gap);
        m_updaters.push_back([=, shown = -1]() mutable {
            const bool on = state();
            if (shown == int(on))
                return;
            shown = on;
            button->SetLabel(name + ": " + (on ? _L("On") : _L("Off")));
            button->SetStyle(on ? ButtonStyle::Confirm : ButtonStyle::Regular, ButtonType::Choice);
            tuning->Layout();
        });
    };
    if (m_status.light)
        add_switch(_L("Light"), [=] { return m_status.light.value_or(false); },
                   [=](bool on) { send([&](const auto& p) { return Lan::set_light(p, on); }); });
    if (caps.filtration) {
        auto internal = [=] { return m_status.internal_fan.value_or(false); };
        auto external = [=] { return m_status.external_fan.value_or(false); };
        add_switch(_L("Internal filtration"), internal, [=](bool on) { send([&](const auto& p) { return Lan::set_filtration(p, on, external()); }); });
        add_switch(_L("External filtration"), external, [=](bool on) { send([&](const auto& p) { return Lan::set_filtration(p, internal(), on); }); });
    }
    if (caps.clear_error) {
        auto* button = make_button(tuning, _L("Clear error"), [=] {
            send([&](const auto& p) { return Lan::clear_error(p, m_status.error_code); });
        });
        switches->Add(button, 0, wxRIGHT | wxBOTTOM, gap);
        m_updaters.push_back([=] { button->Enable(!m_status.error_code.empty()); });
    }

    if (caps.motion) {
        auto* motion = add_card(_L("Movement"));
        auto* pad    = new wxGridBagSizer(gap / 2, gap / 2);
        motion->body->Add(pad, 0, wxALIGN_CENTER);
        auto add_move = [&](const wxString& label, wxGBPosition at, std::function<void()> action, std::function<bool()> allowed,
                            ButtonStyle style = ButtonStyle::Regular) {
            auto* button = make_button(motion, label, std::move(action), style);
            button->SetMinSize(FromDIP(wxSize(56, 36)));
            pad->Add(button, at, wxDefaultSpan, wxEXPAND);
            m_updaters.push_back([button, allowed] { button->Enable(allowed()); });
        };
        auto idle = [=] { return m_status.idle(); };
        auto hot  = [=] { return m_status.idle() && !m_status.nozzles.empty() && m_status.nozzles[0].current >= MIN_EXTRUDE_TEMP; };
        auto axis = [&](char name, int mm, int row, int column) {
            add_move(wxString::Format("%c %+d", wxChar(name - 'a' + 'A'), mm), wxGBPosition(row, column),
                     [=] { send([&](const auto& p) { return Lan::move(p, name, mm); }); }, idle);
        };
        axis('y', 10, 0, 2);
        axis('y', 1, 1, 2);
        axis('x', -10, 2, 0);
        axis('x', -1, 2, 1);
        add_move(_L("Home"), wxGBPosition(2, 2), [=] { send([](const auto& p) { return Lan::home(p); }); }, idle, ButtonStyle::Confirm);
        axis('x', 1, 2, 3);
        axis('x', 10, 2, 4);
        axis('y', -1, 3, 2);
        axis('y', -10, 4, 2);
        pad->Add(2 * gap, 1, wxGBPosition(0, 5));
        axis('z', 10, 0, 6);
        axis('z', 1, 1, 6);
        axis('z', -1, 3, 6);
        axis('z', -10, 4, 6);
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        for (const int mm : {-10, 10}) {
            auto* button = make_button(motion, mm < 0 ? _L("Retract 10 mm") : _L("Extrude 10 mm"),
                                       [=] { send([&](const auto& p) { return Lan::extrude(p, mm); }); });
            row->Add(button, 0, wxLEFT | wxRIGHT, gap / 2);
            m_updaters.push_back([=] { button->Enable(hot()); });
        }
        motion->body->Add(row, 0, wxALIGN_CENTER | wxTOP, 2 * gap);
    }

    wxGetApp().UpdateDarkUIWin(m_controls);
    m_controls->Layout();
    m_scroll->FitInside();
    Layout();
}

void FlashforgeDevicePage::ask_temperature(const wxString& name, int max, const std::function<void(int)>& apply)
{
    const unsigned generation = m_generation;
    FormDialog     dlg(this, name);
    TextInput*     input = dlg.add_text(_L("Temperature"), "");
    if (!dlg.run(wxString::Format(_L("Enter a whole number from 0 to %d."), max) + " " + _L("0 turns the heater off.")) || generation != m_generation || !m_online)
        return;
    long number = 0;
    if (!from_u8(text_of(input)).ToLong(&number) || number < 0 || number > max) {
        show_error(this, wxString::Format(_L("Enter a whole number from 0 to %d."), max));
        return;
    }
    apply(int(number));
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
    m_print_file->Enable(m_online && m_status.idle() && m_start_until == 0 && m_file_list->GetSelection() != wxNOT_FOUND);
    const auto* printer = current();
    // Models without a camera, such as the AD5X, get no empty card.
    const bool camera = has_printer && (m_camera != nullptr || !m_online || !m_status.camera_url.empty());
    if (m_welcome->IsShown() == has_printer || m_camera_card->IsShown() != camera) {
        m_scroll->GetSizer()->Show(m_welcome, !has_printer);
        m_scroll->GetSizer()->Show(m_columns, has_printer, true);
        m_camera_card->Show(camera);
        m_camera_panel->Show(m_camera != nullptr);
        m_scroll->Layout();
        m_scroll->FitInside();
    }
    m_camera_button->Enable(m_camera != nullptr || (m_online && printer != nullptr && !Lan::camera_stream(*printer, m_status.camera_url).empty()));

    wxString summary, job, percent;
    if (m_online) {
        wxArrayString lines;
        if (!m_status.job_name.empty()) {
            job     = from_u8(m_status.job_name);
            percent = wxString::Format("%.0f %%", 100 * m_status.progress);
            wxString line;
            if (m_status.layer_count > 0)
                line = _L("Layer") + wxString::Format(" %d / %d", m_status.layer, m_status.layer_count);
            if (m_status.job_active())
                line += (line.empty() ? "" : "   ") + _L("Time left") + ": " + duration(m_status.remaining_s);
            if (!line.empty())
                lines.push_back(line);
        } else
            job = _L("Nothing is printing.");
        if (!m_status.error_code.empty())
            lines.push_back(_L("Error") + ": " + from_u8(m_status.error_code));
        if (m_status.door_open.value_or(false) && m_status.model != Lan::Model::Creator5)
            lines.push_back(_L("The door is open."));
        wxString about = from_u8(m_status.model_name.empty() ? m_status.name : m_status.model_name);
        if (!m_status.firmware.empty())
            about += "   " + _L("Firmware") + " " + from_u8(m_status.firmware);
        lines.push_back(about);
        summary = wxJoin(lines, '\n', 0);
    }
    if (m_summary->GetLabel() != summary || m_job->GetLabel() != job || m_percent->GetLabel() != percent) {
        m_summary->SetLabel(summary);
        m_job->SetLabel(job);
        m_percent->SetLabel(percent);
        m_job->GetParent()->Layout();
        m_scroll->Layout();
    }
    static_cast<JobBar*>(m_progress)->set(m_online ? m_status.progress : 0);
    if (m_online)
        for (const auto& update : m_updaters)
            update();
}

void FlashforgeDevicePage::set_message(const wxString& text, bool is_error)
{
    static_cast<StatusChip*>(m_chip)->set(text, is_error ? ALERT : m_online ? ACCENT : DIMMED);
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
