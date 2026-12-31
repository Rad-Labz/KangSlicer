#include "BambuWebPane.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "WebViewDialog.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/WebView.hpp"
#include "libslic3r/Thread.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/BBLNetworkPlugin.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <wx/base64.h>
#include <wx/sizer.h>
#include <wx/uri.h>
#include <wx/webview.h>

#ifdef __WXGTK__
#include <gtk/gtk.h>
#endif

using json = nlohmann::json;

namespace Slic3r { namespace GUI {

static wxString makerworld_host()
{
    return from_u8(wxGetApp().get_model_http_url(wxGetApp().app_config->get_country_code()));
}

// Whether `url` is a page of MakerWorld itself. Only those may ask the app for something.
static bool is_makerworld(const wxString &url)
{
    const wxURI page(url), host(makerworld_host());
    return page.GetScheme().IsSameAs("https", false) && page.GetServer().IsSameAs(host.GetServer(), false) &&
           !page.HasUserInfo() && (!page.HasPort() || page.GetPort() == "443");
}

static bool is_web(const wxString &url)
{
    const wxString lower = url.Lower();
    return lower.StartsWith("https://") || lower.StartsWith("http://");
}

static std::string text(const json &object, const char *key)
{
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// Saves a model made in MakerLab in the download folder and returns its path, empty if that failed.
static std::string save_model(const std::string &base64, const std::string &name, const std::string &extension)
{
    const wxMemoryBuffer data = wxBase64Decode(base64.data(), base64.size(), wxBase64DecodeMode_SkipWS);
    std::string          stem = sanitize_file_basename(name);
    if (stem.empty())
        stem = "makerlab";

    try {
        const boost::filesystem::path folder(wxGetApp().app_config->get("download_path"));
        std::string                   file;
        if (!data.IsEmpty() && find_unused_filename(folder, stem + extension, {}, file)) {
            const std::string           path = (folder / file).string();
            boost::nowide::ofstream     out(path, std::ios::binary);
            out.write(static_cast<const char *>(data.GetData()), data.GetDataLen());
            out.close();
            if (out)
                return path;
        }
    } catch (const std::exception &e) {
        BOOST_LOG_TRIVIAL(error) << "MakerLab: cannot save the model: " << e.what();
        return {};
    }
    BOOST_LOG_TRIVIAL(error) << "MakerLab: cannot save the model, " << data.GetDataLen() << " bytes";
    return {};
}

BambuWebPane::BambuWebPane(wxWindow *parent, const wxString &start_url)
    : wxPanel(parent), m_start_url(start_url)
{
    SetBackgroundColour(*wxWHITE);

    auto toolbar_button = [this](const wxString &icon, const wxString &tooltip) {
        auto button = new Button(this, wxEmptyString, icon, 0, 16);
        button->SetStyle(ButtonStyle::Regular, ButtonType::Icon);
        button->SetMinSize(FromDIP(wxSize(32, 32)));
        button->SetCornerRadius(FromDIP(16));
        button->SetToolTip(tooltip);
        button->SetCanFocus(false);
        return button;
    };
    auto back    = toolbar_button("mall_control_back", _L_CONTEXT("Back", "Navigation"));
    auto refresh = toolbar_button("mall_control_refresh", _L("Refresh"));
    auto browser = toolbar_button("open_in_browser", _L("Open in browser"));

    auto toolbar = new wxBoxSizer(wxHORIZONTAL);
    toolbar->Add(back, 0, wxRIGHT, FromDIP(8));
    toolbar->Add(refresh);
    toolbar->AddStretchSpacer();
    toolbar->Add(browser);

    m_browser = WebView::CreateWebView(this, wxEmptyString);

    m_error      = new wxPanel(this);
    m_error->SetBackgroundColour(*wxWHITE);
    auto message = new Label(m_error, Label::Body_14, _L("MakerWorld cannot be reached. Please check your internet connection."));
    auto retry   = new Button(m_error, _L("Try again"));
    retry->SetStyle(ButtonStyle::Confirm, ButtonType::Choice);
    auto error_sizer = new wxBoxSizer(wxVERTICAL);
    error_sizer->AddStretchSpacer();
    error_sizer->Add(message, 0, wxALIGN_CENTER_HORIZONTAL | wxBOTTOM, FromDIP(16));
    error_sizer->Add(retry, 0, wxALIGN_CENTER_HORIZONTAL);
    error_sizer->AddStretchSpacer();
    m_error->SetSizer(error_sizer);
    m_error->Hide();

    auto sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(toolbar, 0, wxEXPAND | wxALL, FromDIP(8));
    sizer->Add(m_browser, 1, wxEXPAND);
    sizer->Add(m_error, 1, wxEXPAND);
    SetSizer(sizer);
    wxGetApp().UpdateDarkUIWin(this);

    back->Bind(wxEVT_BUTTON, [this](auto &) {
        if (m_browser->CanGoBack())
            m_browser->GoBack();
    });
    refresh->Bind(wxEVT_BUTTON, [this](auto &) {
        if (m_error->IsShown())
            load(m_url);
        else
            m_browser->Reload();
    });
    browser->Bind(wxEVT_BUTTON, [this](auto &) {
        const wxString page = m_browser->GetCurrentURL();
        wxLaunchDefaultBrowser(is_web(page) ? page : m_start_url);
    });
    retry->Bind(wxEVT_BUTTON, [this](auto &) { load(m_url); });

    // Handled here and not passed on: the panel around this one handles the events of the home page.
    m_browser->Bind(wxEVT_WEBVIEW_NAVIGATING, &BambuWebPane::on_navigating, this);
    m_browser->Bind(wxEVT_WEBVIEW_NAVIGATED, &BambuWebPane::on_navigated, this);
    m_browser->Bind(wxEVT_WEBVIEW_LOADED, [](wxWebViewEvent &) {});
    m_browser->Bind(wxEVT_WEBVIEW_TITLE_CHANGED, [](wxWebViewEvent &) {});
    m_browser->Bind(wxEVT_WEBVIEW_ERROR, [this](wxWebViewEvent &evt) {
        BOOST_LOG_TRIVIAL(warning) << "MakerWorld: error " << evt.GetInt() << " " << WebView::RedactUrl(evt.GetURL()).ToUTF8().data();
        // WebView2 also calls it an aborted connection when the next page or a download takes over.
        if (evt.GetInt() == wxWEBVIEW_NAV_ERR_CONNECTION && !evt.GetString().EndsWith("CONNECTION_ABORTED"))
            show_error(true);
    });
#ifdef __WXGTK__
    // wxWidgets does not tell a missing connection from a cancelled load here, so ask WebKit itself.
    // TRUE keeps its own error page away.
    gboolean (*load_failed)(void *, int, const char *, GError *, gpointer) = [](void *, int, const char *, GError *error, gpointer pane) -> gboolean {
        const bool offline = error->domain == G_RESOLVER_ERROR || (error->domain == G_IO_ERROR && error->code != G_IO_ERROR_CANCELLED);
        if (offline)
            static_cast<BambuWebPane *>(pane)->show_error(true);
        return offline;
    };
    if (void *view = m_browser->GetNativeBackend())
        g_signal_connect(view, "load-failed", G_CALLBACK(load_failed), this);
#endif
    m_browser->Bind(wxEVT_WEBVIEW_NEWWINDOW, [](wxWebViewEvent &evt) {
        const wxString url = evt.GetURL();
        evt.Veto();
        if (is_web(url))
            wxGetApp().CallAfter([url] { wxLaunchDefaultBrowser(url); });
    });
    m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &BambuWebPane::on_message, this);
}

void BambuWebPane::show_error(bool show)
{
    if (m_error->IsShown() == show)
        return;
    m_error->Show(show);
    m_browser->Show(!show);
    Layout();
}

void BambuWebPane::open(const wxString &url)
{
    NetworkAgent     *agent = wxGetApp().getAgent();
    const std::string user  = agent && agent->is_user_login(BBL_CLOUD_PROVIDER) ? agent->get_user_id(BBL_CLOUD_PROVIDER) : std::string();
    const bool        same_user = m_loaded && user == m_user;

    if (same_user && url.empty())
        return;
    if (same_user && !m_error->IsShown()) {
        m_url = url;
        m_browser->LoadURL(url);
        return;
    }

    wxString page = url;
    if (page.empty()) {
        // Go on where the user was, unless that was the page to sign in.
        page = m_browser->GetCurrentURL();
        if (!is_makerworld(page) || page.Contains("/login") || page.Contains("/sign-in") || page.Contains("/agree-terms"))
            page = m_start_url;
    }
    m_loaded = true;
    m_user   = user;
    load(page);
}

// Loads `url` by way of MakerWorld's sign-in or sign-out address, so that the page belongs to the
// account the app is signed in with. The ticket for that comes from Bambu's network plug-in.
void BambuWebPane::load(const wxString &url)
{
    show_error(false);
    m_url = url;

    const int      request = ++m_request;
    const wxString host    = makerworld_host();
    const wxString target  = from_u8(Http::url_encode(into_u8(url)));
    auto load_url = [self = std::weak_ptr<BambuWebPane *>(m_self), request](const wxString &address) {
        const auto pane = self.lock();
        if (pane && (*pane)->m_request == request)
            (*pane)->m_browser->LoadURL(address);
    };
    if (m_user.empty()) {
        // Deferred: the script handler of a new web view is added in a queued call, too.
        m_browser->CallAfter([load_url, address = host + "api/sign-out?to=" + target] { load_url(address); });
        return;
    }

    Slic3r::create_thread([load_url, host = into_u8(host), target = into_u8(target), page = into_u8(url)] {
        auto       &plugin  = BBLNetworkPlugin::instance();
        const auto  request = plugin.get_request_bind_ticket();
        std::string ticket;
        const int   result = request && plugin.get_agent() ? request(plugin.get_agent(), &ticket) : -1;
        if (result != 0)
            BOOST_LOG_TRIVIAL(warning) << "MakerWorld: no sign-in ticket, error " << result;
        const std::string address = result == 0 && !ticket.empty() ? host + "api/sign-in/ticket?to=" + target + "&ticket=" + ticket : page;
        wxGetApp().CallAfter([load_url, address] { load_url(from_u8(address)); });
    }).detach();
}

void BambuWebPane::on_navigating(wxWebViewEvent &evt)
{
    const wxString    url  = evt.GetURL();
    const std::string link = into_u8(url);

    // "Open in Bambu Studio"
    if (is_supported_open_protocol(link)) {
        evt.Veto();
        if (is_makerworld(m_browser->GetCurrentURL()))
            wxGetApp().CallAfter([link] { wxGetApp().start_download(link); });
        return;
    }

    const wxString path = WebView::RedactUrl(url).Lower();
    if (is_web(url))
        for (const char *extension : {".3mf", ".stl", ".step", ".stp", ".zip", ".pdf"})
            if (path.EndsWith(extension)) {
                evt.Veto();
                wxGetApp().CallAfter([url] { wxLaunchDefaultBrowser(url); });
                return;
            }

#ifndef _WIN32
    // Unlike WebView2, WebKit cannot save what a page offers as a blob: read it in the page and send
    // it here as a message.
    if (url.StartsWith("blob:") && is_makerworld(m_browser->GetCurrentURL())) {
        evt.Veto();
        const wxString script = "(function(url){"
            "var name='makerlab.stl';"
            "document.querySelectorAll('a[download]').forEach(function(a){if(a.href===url&&a.download)name=a.download;});"
            "fetch(url).then(function(r){return r.arrayBuffer();}).then(function(buffer){"
            "var bytes=new Uint8Array(buffer),binary='';"
            "for(var i=0;i<bytes.length;i+=32768)binary+=String.fromCharCode.apply(null,bytes.subarray(i,i+32768));"
            "var project=/\\.3mf$/i.test(name),stem=name.replace(/\\.(stl|3mf)$/i,'');"
            "window.wx.postMessage(JSON.stringify(project?"
            "{command:'homepage_makerlab_open_3mf_binary','3mf':btoa(binary),'3mf_name':stem}:"
            "{command:'homepage_makerlab_stl_download',file_data:btoa(binary),file_name:stem}));"
            "});})(" + from_u8(json(link).dump()) + ")";
        CallAfter([this, script] { WebView::RunScript(m_browser, script); });
    }
#endif
}

void BambuWebPane::on_navigated(wxWebViewEvent &evt)
{
    // Going back ends at the first page, not at the empty one the view started with.
    if (evt.GetURL() == "about:blank" && m_browser->CanGoForward())
        m_browser->GoForward();
#ifdef _WIN32
    // Sent only for a page that did load.
    else if (evt.GetURL() != "about:blank")
        show_error(false);
#endif
}

// What MakerWorld may ask for; the names are those of Bambu Studio.
void BambuWebPane::on_message(wxWebViewEvent &evt)
{
    const wxString page = evt.GetURL().empty() ? m_browser->GetCurrentURL() : evt.GetURL();
    if (!is_makerworld(page)) {
        BOOST_LOG_TRIVIAL(warning) << "MakerWorld: ignored a message from " << WebView::RedactUrl(page).ToUTF8().data();
        return;
    }
    const json message = json::parse(evt.GetString().utf8_string(), nullptr, false);
    if (!message.is_object())
        return;
    const std::string command = text(message, "command");

    // Deferred: dialogs must not open while the web view is still handing over the message.
    if (command == "makerworld_model_open") {
        const auto model = message.find("model");
        if (model == message.end() || !model->is_object())
            return;
        const wxString url = from_u8(Http::url_decode(text(*model, "url")));
        if (is_web(url))
            wxGetApp().CallAfter([url] { wxGetApp().request_model_download(url); });
    } else if (command == "common_openurl") {
        const wxString url = from_u8(text(message, "url"));
        if (is_web(url))
            wxGetApp().CallAfter([url] { wxLaunchDefaultBrowser(url); });
    } else if (command == "homepage_login_or_register") {
        wxGetApp().CallAfter([] { wxGetApp().request_login(true, BBL_CLOUD_PROVIDER); });
    } else if (command == "homepage_leftmenu_switch") {
        const std::string menu = text(message, "menu");
        wxGetApp().CallAfter([menu] {
            if (WebViewPanel *home = WebViewPanel::if_built())
                home->open_bambu_menu(menu);
        });
    } else if (command == "homepage_makerlab_open_3mf_binary") {
        const std::string path = save_model(text(message, "3mf"), text(message, "3mf_name"), ".3mf");
        wxGetApp().CallAfter([path] {
            if (path.empty())
                GUI::show_error(nullptr, _L("The model could not be saved in the download folder."));
            else
                wxGetApp().request_open_project(path);
        });
    } else if (command == "homepage_makerlab_stl_download") {
        json reply;
        reply["command"]   = command;
        reply["file_name"] = text(message, "file_name");
        reply["result"]    = save_model(text(message, "file_data"), text(message, "file_name"), ".stl").empty() ? "fail" : "success";
        if (const auto id = message.find("sequence_id"); id != message.end())
            reply["sequence_id"] = *id;
        CallAfter([this, script = "window.postMessage(" + reply.dump(-1, ' ', true, json::error_handler_t::replace) + ")"] {
            WebView::RunScript(m_browser, from_u8(script));
        });
    } else {
        BOOST_LOG_TRIVIAL(warning) << "MakerWorld: ignored command " << command.substr(0, 64);
    }
}

}} // namespace Slic3r::GUI
