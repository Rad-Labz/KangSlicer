#ifndef slic3r_GUI_StaticBox_hpp_
#define slic3r_GUI_StaticBox_hpp_

#include "../wxExtensions.hpp"
#include "StateHandler.hpp"

#include <wx/anybutton.h>
#include <wx/checklst.h>
#include <wx/gdicmn.h>
#include "slic3r/GUI/Widgets/StateColor.hpp"
#include <wx/colour.h>
#include <wx/peninfobase.h>
#include <wx/event.h>
#include <wx/window.h>

class wxDC;

class StaticBox : public wxWindow
{
public:
    StaticBox();

    StaticBox(wxWindow* parent,
             wxWindowID      id        = wxID_ANY,
             const wxPoint & pos       = wxDefaultPosition,
             const wxSize &  size      = wxDefaultSize,
             long style = 0);

    bool Create(wxWindow* parent,
        wxWindowID      id        = wxID_ANY,
        const wxPoint & pos       = wxDefaultPosition,
        const wxSize &  size      = wxDefaultSize,
        long style = 0);

    void SetCornerRadius(double radius);

    void SetBorderWidth(int width);

    void SetTopMargin(int margin); // ORCA

    void SetBorderColor(StateColor const & color);

    void SetBorderColorNormal(wxColor const &color);

    void SetBorderStyle(wxPenStyle style);

    void SetBackgroundColor(StateColor const &color);

    void SetBackgroundColorNormal(wxColor const &color);

    void SetBackgroundColor2(StateColor const &color);

    // A large rounded card on the page, and a smaller rounded tile for one control on a card.
    void SetCardStyle();
    void SetTileStyle();

    // Light mode values; StateColor maps them in dark mode.
    static wxColour CardColor() { return wxColour("#F1F1F1"); }
    static wxColour TileColor() { return wxColour("#DFDFDF"); }

    static wxColor GetParentBackgroundColor(wxWindow * parent);

    // Rounds a rectangle that is already drawn, by painting its corners in the colour behind it.
    static void RoundCorners(wxDC &dc, const wxRect &rect, double radius, const wxColour &behind);

    void ShowBadge(bool show);

protected:
    void eraseEvent(wxEraseEvent& evt);

    void sizeEvent(wxSizeEvent& evt);

    void paintEvent(wxPaintEvent& evt);

    void render(wxDC& dc);

    virtual void doRender(wxDC& dc);

protected:
    double radius;
    int border_width = 1;
    int top_margin = 0;
    wxPenStyle border_style = wxPENSTYLE_SOLID;
    StateHandler state_handler;
    StateColor   border_color;
    StateColor   background_color;
    StateColor   background_color2;
    ScalableBitmap badge;

    DECLARE_EVENT_TABLE()
};

#endif // !slic3r_GUI_StaticBox_hpp_
