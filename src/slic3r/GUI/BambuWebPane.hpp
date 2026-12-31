#ifndef slic3r_BambuWebPane_hpp_
#define slic3r_BambuWebPane_hpp_

#include <memory>
#include <string>

#include <wx/panel.h>
#include <wx/string.h>

class wxWebView;
class wxWebViewEvent;

namespace Slic3r { namespace GUI {

// A MakerWorld page (online models or MakerLab) under a small toolbar, shown beside the menu of the
// home page. It is signed in with the app's Bambu account if there is one.
class BambuWebPane : public wxPanel
{
public:
    BambuWebPane(wxWindow *parent, const wxString &start_url);

    // Loads `url`. An empty one keeps the page that is open, but signs it in again if the account
    // of the app has changed.
    void open(const wxString &url = {});

private:
    void load(const wxString &url);
    void show_error(bool show);
    void on_navigating(wxWebViewEvent &evt);
    void on_navigated(wxWebViewEvent &evt);
    void on_message(wxWebViewEvent &evt);

    wxString    m_start_url;
    wxString    m_url;           // what was asked for last, for "Try again"
    std::string m_user;          // the account the page was loaded with
    bool        m_loaded{false}; // a page was asked for
    int         m_request{0};    // only the newest sign-in counts
    wxWebView  *m_browser;
    wxPanel    *m_error;

    // Lets a sign-in that is still running notice that the pane is gone.
    std::shared_ptr<BambuWebPane *> m_self{std::make_shared<BambuWebPane *>(this)};
};

}} // namespace Slic3r::GUI

#endif
