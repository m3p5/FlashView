#include "MainFrame.h"

#include "App.h"

#include <wx/aboutdlg.h>
#include <wx/filename.h>
#include <wx/stdpaths.h>
#include <wx/datetime.h>
#include <wx/dcbuffer.h>
#include <wx/config.h>

#include <algorithm>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#ifndef FLASHVIEW_VERSION
#  define FLASHVIEW_VERSION "0.0.0"
#endif

static const wxString APP_VERSION = wxString::FromUTF8(FLASHVIEW_VERSION);

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
using socket_t = SOCKET;
static constexpr socket_t kInvalidSocket = INVALID_SOCKET;
#else
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <unistd.h>
using socket_t = int;
static constexpr socket_t kInvalidSocket = -1;
#endif

static int ffmpegInterruptCb(void* opaque) {
    // Return 1 to abort any blocking FFmpeg call when m_running is false
    return static_cast<std::atomic<bool>*>(opaque)->load() ? 0 : 1;
}

static void CloseSocket(socket_t sock) {
    if (sock == kInvalidSocket) return;
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif
}

static bool SetSocketTimeouts(socket_t sock, int timeoutSec) {
#ifdef _WIN32
    DWORD timeoutMs = static_cast<DWORD>(timeoutSec) * 1000;
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs)) != 0)
        return false;
    if (setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO,
                   reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs)) != 0)
        return false;
#else
    struct timeval tv{};
    tv.tv_sec = timeoutSec;
    tv.tv_usec = 0;
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0)
        return false;
    if (setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0)
        return false;
#endif
    return true;
}

static bool SendAll(socket_t sock, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int n = send(sock, data + sent, static_cast<int>(len - sent), 0);
        if (n == SOCKET_ERROR || n == 0) return false;
#else
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        ssize_t n = send(sock, data + sent, len - sent, flags);
        if (n <= 0) return false;
#endif
        sent += static_cast<size_t>(n);
    }
    return true;
}

static bool RecvUntilOk(socket_t sock, std::string& response) {
    response.clear();
    char buf[512];
    while (response.size() < 4096) {
#ifdef _WIN32
        int n = recv(sock, buf, static_cast<int>(sizeof(buf)), 0);
        if (n == SOCKET_ERROR || n == 0) return false;
#else
        ssize_t n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) return false;
#endif
        response.append(buf, static_cast<size_t>(n));
        if (response.find("ok") != std::string::npos)
            return true;
    }
    return false;
}

static bool ResponseIndicatesSuccess(const std::string& response) {
    if (response.find("ok") == std::string::npos)
        return false;
    if (response.find("Failed") != std::string::npos)
        return false;
    if (response.find("Error") != std::string::npos)
        return false;
    return true;
}

// Expand a bare IP/hostname into the default Adventurer camera stream URL.
// Full URLs that already contain a scheme are preserved as entered.
static wxString NormalizeStreamUrl(wxString input) {
    input.Trim(true).Trim(false);
    if (input.IsEmpty() || input.Contains("://"))
        return input;

    wxString hostPort = input;
    wxString path;
    const int slash = hostPort.Find('/');
    if (slash != wxNOT_FOUND) {
        path = hostPort.Mid(slash);
        hostPort = hostPort.Left(slash);
    }

    // Bracketed IPv6 literals already contain colons; only add the default
    // camera port when the host token has no port separator.
    const bool hasPort = hostPort.StartsWith("[")
        ? hostPort.Contains("]:")
        : hostPort.Contains(":");
    if (!hasPort)
        hostPort += ":8080";

    if (path.IsEmpty())
        path = "/?action=stream";

    return "http://" + hostPort + path;
}

// ─────────────────────────────────────────────
//  VideoPanel
// ─────────────────────────────────────────────
wxBEGIN_EVENT_TABLE(VideoPanel, wxPanel)
    EVT_PAINT(VideoPanel::OnPaint)
    EVT_SIZE(VideoPanel::OnSize)
wxEND_EVENT_TABLE()

VideoPanel::VideoPanel(wxWindow* parent)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
              wxFULL_REPAINT_ON_RESIZE)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetBackgroundColour(*wxBLACK);
}

void VideoPanel::SetFrame(const wxImage& img) {
    m_image = img;
    // Scale to panel size, maintaining aspect ratio
    wxSize sz = GetClientSize();
    if (sz.x > 0 && sz.y > 0 && m_image.IsOk()) {
        double scaleX = (double)sz.x / m_image.GetWidth();
        double scaleY = (double)sz.y / m_image.GetHeight();
        double scale  = std::min(scaleX, scaleY);
        int newW = (int)(m_image.GetWidth()  * scale);
        int newH = (int)(m_image.GetHeight() * scale);
        m_bitmap = wxBitmap(m_image.Scale(newW, newH, wxIMAGE_QUALITY_BILINEAR));
    }
    Refresh(false);
}

void VideoPanel::Clear() {
    m_image  = wxImage();
    m_bitmap = wxBitmap();
    Refresh(false);
}

void VideoPanel::OnPaint(wxPaintEvent&) {
    wxAutoBufferedPaintDC dc(this);
    dc.SetBackground(*wxBLACK_BRUSH);
    dc.Clear();

    if (!m_bitmap.IsOk()) {
        // Draw placeholder text
        dc.SetTextForeground(wxColour(80, 80, 80));
        dc.SetFont(wxFont(14, wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
                          wxFONTWEIGHT_NORMAL));
        wxSize sz = GetClientSize();
        wxString msg("No stream connected");
        wxSize tsz = dc.GetTextExtent(msg);
        dc.DrawText(msg, (sz.x - tsz.x) / 2, (sz.y - tsz.y) / 2);
        return;
    }

    wxSize sz  = GetClientSize();
    wxSize bsz = m_bitmap.GetSize();
    int x = (sz.x - bsz.x) / 2;
    int y = (sz.y - bsz.y) / 2;
    dc.DrawBitmap(m_bitmap, x, y, false);
}

void VideoPanel::OnSize(wxSizeEvent& evt) {
    // Re-scale cached bitmap on resize
    if (m_image.IsOk()) {
        wxSize sz = evt.GetSize();
        if (sz.x > 0 && sz.y > 0) {
            double scaleX = (double)sz.x / m_image.GetWidth();
            double scaleY = (double)sz.y / m_image.GetHeight();
            double scale  = std::min(scaleX, scaleY);
            int newW = (int)(m_image.GetWidth()  * scale);
            int newH = (int)(m_image.GetHeight() * scale);
            m_bitmap = wxBitmap(m_image.Scale(newW, newH, wxIMAGE_QUALITY_BILINEAR));
        }
    }
    Refresh(false);
    evt.Skip();
}

// ─────────────────────────────────────────────
//  MainFrame – event table
// ─────────────────────────────────────────────
wxBEGIN_EVENT_TABLE(MainFrame, wxFrame)
    EVT_BUTTON(ID_CONNECT,    MainFrame::OnConnect)
    EVT_BUTTON(ID_DISCONNECT, MainFrame::OnDisconnect)
    EVT_BUTTON(ID_SNAPSHOT,   MainFrame::OnSnapshot)
    EVT_BUTTON(ID_LIGHT,      MainFrame::OnLight)
    EVT_TIMER(ID_FRAME_TIMER, MainFrame::OnFrameTimer)
    EVT_CLOSE(              MainFrame::OnClose)
    EVT_MENU(wxID_EXIT,     MainFrame::OnExit)
    EVT_MENU(wxID_ABOUT,    MainFrame::OnAbout)
wxEND_EVENT_TABLE()

// ─────────────────────────────────────────────
//  MainFrame – construction
// ─────────────────────────────────────────────
MainFrame::MainFrame()
    : wxFrame(nullptr, wxID_ANY, "Flashforge 3D Printer Camera Viewer",
              wxDefaultPosition, wxSize(900, 620)),
      m_frameTimer(this, ID_FRAME_TIMER)
{
    BuildMenuBar();
    BuildUI();

    // Minimum size: wide enough for the full toolbar without clipping,
    // tall enough for toolbar (44) + a usable video area (240) + status bar (24)
    SetMinSize(wxSize(660, 308));

    Centre();
}

MainFrame::~MainFrame() {
    m_alive->store(false);
    StopStream();
    JoinLightThread();
}

void MainFrame::BuildUI() {
    SetBackgroundColour(wxColour(30, 30, 30));

    wxBoxSizer* root = new wxBoxSizer(wxVERTICAL);

    // ── Top toolbar ──────────────────────────────────
    wxPanel* toolbar = new wxPanel(this, wxID_ANY);
    toolbar->SetBackgroundColour(wxColour(45, 45, 45));
    wxBoxSizer* tbSizer = new wxBoxSizer(wxHORIZONTAL);

    auto label = [&](const wxString& text) {
        auto* l = new wxStaticText(toolbar, wxID_ANY, text);
        l->SetForegroundColour(wxColour(180, 180, 180));
        return l;
    };

    tbSizer->AddSpacer(8);
    tbSizer->Add(label("URL:"), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);

    m_urlCtrl = new wxTextCtrl(toolbar, wxID_ANY, "",
                               wxDefaultPosition, wxSize(340, -1));
    tbSizer->Add(m_urlCtrl, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 16);

    // Buttons
    m_connectBtn = new wxButton(toolbar, ID_CONNECT, "Connect",
                                wxDefaultPosition, wxSize(90, 28));
    m_connectBtn->SetBackgroundColour(wxColour(0, 120, 60));
    m_connectBtn->SetForegroundColour(*wxWHITE);
    tbSizer->Add(m_connectBtn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);

    m_disconnectBtn = new wxButton(toolbar, ID_DISCONNECT, "Disconnect",
                                   wxDefaultPosition, wxSize(90, 28));
    m_disconnectBtn->SetBackgroundColour(wxColour(140, 30, 30));
    m_disconnectBtn->SetForegroundColour(*wxWHITE);
    m_disconnectBtn->Enable(false);
    tbSizer->Add(m_disconnectBtn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);

    m_snapshotBtn = new wxButton(toolbar, ID_SNAPSHOT, "Snapshot",
                                 wxDefaultPosition, wxSize(90, 28));
    m_snapshotBtn->SetBackgroundColour(wxColour(40, 80, 160));
    m_snapshotBtn->SetForegroundColour(*wxWHITE);
    m_snapshotBtn->Enable(false);
    tbSizer->Add(m_snapshotBtn, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 16);

    m_lightBtn = new wxButton(toolbar, ID_LIGHT, "Light",
                              wxDefaultPosition, wxSize(70, 28));
    m_lightBtn->SetBackgroundColour(wxColour(60, 60, 60));
    m_lightBtn->SetForegroundColour(*wxWHITE);
    tbSizer->Add(m_lightBtn, 0, wxALIGN_CENTER_VERTICAL);

    tbSizer->AddStretchSpacer();

    m_fpsLabel = new wxStaticText(toolbar, wxID_ANY, "");
    m_fpsLabel->SetForegroundColour(wxColour(100, 200, 100));
    m_fpsLabel->SetMinSize(wxSize(m_fpsLabel->GetTextExtent("00.0 fps").x, -1));
    tbSizer->Add(m_fpsLabel, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12);

    toolbar->SetSizer(tbSizer);
    toolbar->SetMinSize(wxSize(-1, 44));
    root->Add(toolbar, 0, wxEXPAND);

    // ── Video panel ──────────────────────────────────
    m_videoPanel = new VideoPanel(this);
    m_videoPanel->SetMinSize(wxSize(640, 480));
    root->Add(m_videoPanel, 1, wxEXPAND | wxALL, 4);

    // ── Status bar ───────────────────────────────────
    wxPanel* statusBar = new wxPanel(this, wxID_ANY);
    statusBar->SetBackgroundColour(wxColour(25, 25, 25));
    wxBoxSizer* sbSizer = new wxBoxSizer(wxHORIZONTAL);

    m_statusLabel = new wxStaticText(statusBar, wxID_ANY,
                                     "Ready. Enter printer IP and click Connect.");
    m_statusLabel->SetForegroundColour(wxColour(160, 160, 160));
    sbSizer->AddSpacer(8);
    sbSizer->Add(m_statusLabel, 1, wxALIGN_CENTER_VERTICAL);
    statusBar->SetSizer(sbSizer);
    statusBar->SetMinSize(wxSize(-1, 24));
    root->Add(statusBar, 0, wxEXPAND);

    SetSizer(root);

    // ── Restore persisted settings ───────────────
    LoadSettings();
}

void MainFrame::LoadSettings() {
    wxConfig cfg("FlashView");
    wxString url;
    if (cfg.Read("url", &url)) {
        m_urlCtrl->SetValue(url);
    }
}

void MainFrame::SaveSettings() {
    wxConfig cfg("FlashView");
    cfg.Write("url", m_urlCtrl->GetValue());
    cfg.Flush();
}

// ─────────────────────────────────────────────
//  Helpers
// ─────────────────────────────────────────────
void MainFrame::UpdateStatus(const wxString& msg, bool error) {
    wxColour col = error ? wxColour(220, 80, 80) : wxColour(160, 160, 160);
    m_statusLabel->SetForegroundColour(col);
    m_statusLabel->SetLabel(msg);
}

void MainFrame::SetConnectedState(bool connected) {
    m_connectBtn->Enable(!connected);
    m_disconnectBtn->Enable(connected);
    m_urlCtrl->Enable(!connected);
    UpdateSnapshotEnabled();
}

void MainFrame::UpdateSnapshotEnabled() {
    m_snapshotBtn->Enable(m_disconnectBtn->IsEnabled() && m_hasSessionFrame.load());
}

void MainFrame::ClearPendingFrame() {
    std::lock_guard<std::mutex> lock(m_frameMutex);
    m_pendingFrame = wxImage();
    m_hasNewFrame = false;
    m_hasSessionFrame = false;
}

void MainFrame::PostToUi(std::function<void(MainFrame&)> fn) {
    auto alive = m_alive;
    wxGetApp().CallAfter([this, alive, fn]() {
        if (!alive->load())
            return;
        fn(*this);
    });
}

void MainFrame::JoinLightThread() {
    if (m_lightThread.joinable())
        m_lightThread.join();
}

// ─────────────────────────────────────────────
//  Event handlers
// ─────────────────────────────────────────────
void MainFrame::OnConnect(wxCommandEvent&) {
    if (m_running) return;

    if (m_streamThread.joinable())
        m_streamThread.join();

    wxString url = NormalizeStreamUrl(m_urlCtrl->GetValue());
    if (url.IsEmpty()) {
        UpdateStatus("Please enter a printer IP or stream URL.", true);
        return;
    }
    m_urlCtrl->SetValue(url);

    ClearPendingFrame();
    m_videoPanel->Clear();

    UpdateStatus(wxString::Format("Connecting to %s ...", url));
    SetConnectedState(true);

    m_running = true;
    m_frameCount = 0;
    m_fpsLastTime = wxGetUTCTimeMillis().GetValue();
    m_fpsLabel->SetLabel("");

    SaveSettings();
    m_streamUrl = url.ToStdString();

    const uint64_t generation = ++m_streamGeneration;
    m_streamThread = std::thread(&MainFrame::StreamThread, this, generation);
    m_frameTimer.Start(30); // ~33 fps UI poll
}

void MainFrame::OnDisconnect(wxCommandEvent&) {
    ++m_streamGeneration;
    StopStream();
    ClearPendingFrame();
    m_videoPanel->Clear();
    SetConnectedState(false);
    m_fpsLabel->SetLabel("");
    UpdateStatus("Disconnected.");
}

void MainFrame::OnSnapshot(wxCommandEvent&) {
    wxImage snapshot;
    {
        std::lock_guard<std::mutex> lock(m_frameMutex);
        if (!m_hasSessionFrame.load() || !m_pendingFrame.IsOk()) {
            UpdateStatus("No frame available for snapshot.", true);
            return;
        }
        snapshot = m_pendingFrame;
    }

    wxString docsDir = wxStandardPaths::Get().GetDocumentsDir();
#ifdef __LINUX__
    // On Linux, GetDocumentsDir() returns $HOME when XDG_DOCUMENTS_DIR is unset.
    // Prefer ~/Documents if it exists.
    wxString linuxDocs = wxGetHomeDir() + "/Documents";
    if (wxDirExists(linuxDocs))
        docsDir = linuxDocs;
#endif
    wxString dir = docsDir + wxFileName::GetPathSeparator() + "FlashPrint";
    if (!wxDirExists(dir) &&
        !wxFileName::Mkdir(dir, wxS_DIR_DEFAULT, wxPATH_MKDIR_FULL)) {
        UpdateStatus("Failed to create snapshot directory.", true);
        return;
    }

    wxDateTime now = wxDateTime::UNow();
    wxString stem = wxString::Format("snapshot_%s_%03d",
        now.Format("%Y%m%d_%H%M%S"), now.GetMillisecond());
    wxString filename = stem + ".png";
    wxString fullPath = wxFileName(dir, filename).GetFullPath();
    for (int suffix = 1; wxFileExists(fullPath); ++suffix) {
        filename = wxString::Format("%s_%d.png", stem, suffix);
        fullPath = wxFileName(dir, filename).GetFullPath();
    }

    if (snapshot.SaveFile(fullPath, wxBITMAP_TYPE_PNG)) {
        UpdateStatus(wxString::Format("Snapshot saved: %s", fullPath));
    } else {
        UpdateStatus("Failed to save snapshot.", true);
    }
}

// ─────────────────────────────────────────────
//  Light control helpers
// ─────────────────────────────────────────────
static std::string ExtractHost(const std::string& url) {
    std::string s = url;
    auto schemeEnd = s.find("://");
    if (schemeEnd != std::string::npos) s = s.substr(schemeEnd + 3);
    auto slash = s.find('/');
    if (slash != std::string::npos) s = s.substr(0, slash);

    if (!s.empty() && s.front() == '[') {
        auto close = s.find(']');
        if (close != std::string::npos)
            return s.substr(1, close - 1);
    }

    auto colon = s.find(':');
    if (colon != std::string::npos) s = s.substr(0, colon);
    return s;
}

// Returns empty string on success, error description on failure.
static std::string SendLightCommand(const std::string& host, bool on) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* result = nullptr;
    int gai = getaddrinfo(host.c_str(), "8899", &hints, &result);
    if (gai != 0 || !result) {
        return "Cannot resolve host: " + host;
    }

    socket_t sock = kInvalidSocket;
    for (addrinfo* rp = result; rp != nullptr; rp = rp->ai_next) {
        sock = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (sock == kInvalidSocket)
            continue;

#ifdef __APPLE__
        int nosigpipe = 1;
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, sizeof(nosigpipe));
#endif

        if (!SetSocketTimeouts(sock, 5)) {
            CloseSocket(sock);
            sock = kInvalidSocket;
            continue;
        }

        if (connect(sock, rp->ai_addr, static_cast<int>(rp->ai_addrlen)) == 0)
            break;

        CloseSocket(sock);
        sock = kInvalidSocket;
    }
    freeaddrinfo(result);

    if (sock == kInvalidSocket)
        return "Cannot connect to " + host + ":8899";

    auto exchange = [&](const char* cmd, std::string& response) -> std::string {
        if (!SendAll(sock, cmd, std::strlen(cmd)))
            return std::string("Failed to send command to ") + host;
        if (!RecvUntilOk(sock, response))
            return std::string("No response from ") + host;
        if (!ResponseIndicatesSuccess(response))
            return std::string("Printer rejected command: ") + response;
        return "";
    };

    std::string response;
    std::string err = exchange("~M601 S1\r\n", response);
    if (err.empty())
        err = exchange(on ? "~M146 r255 g255 b255 F0\r\n" : "~M146 r0 g0 b0 F0\r\n",
                       response);
    if (err.empty())
        err = exchange("~M602\r\n", response);
    else {
        // Best-effort control release if a later command failed after M601.
        std::string ignored;
        exchange("~M602\r\n", ignored);
    }

    CloseSocket(sock);
    return err;
}

void MainFrame::OnLight(wxCommandEvent&) {
    std::string host = ExtractHost(m_urlCtrl->GetValue().ToStdString());
    if (host.empty()) {
        UpdateStatus("Cannot determine printer host from URL.", true);
        return;
    }

    JoinLightThread();

    m_lightOn = !m_lightOn;
    bool on = m_lightOn;

    m_lightBtn->SetBackgroundColour(on ? wxColour(200, 160, 30) : wxColour(60, 60, 60));
    m_lightBtn->Refresh();
    m_lightBtn->Enable(false);
    UpdateStatus(wxString::Format("Turning light %s ...", on ? "on" : "off"));

    m_lightThread = std::thread([this, host, on]() {
        std::string err = SendLightCommand(host, on);
        PostToUi([on, err](MainFrame& self) {
            self.m_lightBtn->Enable(true);
            if (err.empty()) {
                self.UpdateStatus(wxString::Format("Light %s.", on ? "on" : "off"));
            } else {
                // Revert optimistic toggle
                self.m_lightOn = !on;
                self.m_lightBtn->SetBackgroundColour(
                    self.m_lightOn ? wxColour(200, 160, 30) : wxColour(60, 60, 60));
                self.m_lightBtn->Refresh();
                self.UpdateStatus(wxString::Format("Light error: %s", err), true);
            }
        });
    });
}

void MainFrame::OnFrameTimer(wxTimerEvent&) {
    // Always check: join finished thread and clean up, even if no frames arrived
    if (!m_running && m_streamThread.joinable()) {
        m_streamThread.join();
        m_frameTimer.Stop();
        ClearPendingFrame();
        SetConnectedState(false);
        m_fpsLabel->SetLabel("");
        return;
    }

    if (!m_hasNewFrame.exchange(false)) return;

    wxImage frame;
    {
        std::lock_guard<std::mutex> lock(m_frameMutex);
        frame = m_pendingFrame;
    }

    if (frame.IsOk()) {
        m_videoPanel->SetFrame(frame);
        m_hasSessionFrame = true;
        UpdateSnapshotEnabled();

        // FPS counter
        m_frameCount++;
        long long now  = wxGetUTCTimeMillis().GetValue();
        long long diff = now - m_fpsLastTime;
        if (diff >= 1000) {
            m_currentFps = m_frameCount * 1000.0 / diff;
            m_fpsLabel->SetLabel(wxString::Format("%.1f fps", m_currentFps));
            m_frameCount  = 0;
            m_fpsLastTime = now;
        }
    }
}

// ─────────────────────────────────────────────
//  Menu bar
// ─────────────────────────────────────────────
void MainFrame::BuildMenuBar()
{
    wxMenuBar* bar = new wxMenuBar;

#ifndef __WXMAC__
    wxMenu* fileMenu = new wxMenu;
    fileMenu->Append(wxID_EXIT, "E&xit\tCtrl+Q");
    bar->Append(fileMenu, "&File");
#endif

    wxMenu* helpMenu = new wxMenu;
    helpMenu->Append(wxID_ABOUT, "&About...");
    bar->Append(helpMenu, "&Help");

    SetMenuBar(bar);
}

void MainFrame::OnExit(wxCommandEvent&) { Close(true); }

void MainFrame::OnAbout(wxCommandEvent&)
{
    wxAboutDialogInfo info;
    info.SetName("FlashView");
    info.SetVersion(APP_VERSION);
    info.SetDescription(
        "Camera viewer for Flashforge 3D printers.\n\n"
        "Enter the printer's IP address or stream\n"
        "URL and click Connect.\n"
        "Snapshots are saved to:\n"
        "        ~/Documents/FlashPrint/");
    info.SetCopyright("(C) 2025-2026");
    info.AddDeveloper("m3p5 - C++ with wxWidgets & FFmpeg");
    wxAboutBox(info, this);
}

// ─────────────────────────────────────────────
//  Close
// ─────────────────────────────────────────────
void MainFrame::OnClose(wxCloseEvent& evt) {
    m_alive->store(false);
    StopStream();
    JoinLightThread();
    SaveSettings();
    evt.Skip();
}

// ─────────────────────────────────────────────
//  StopStream
// ─────────────────────────────────────────────
void MainFrame::StopStream() {
    m_running = false;
    m_frameTimer.Stop();
    if (m_streamThread.joinable())
        m_streamThread.join();
}

// ─────────────────────────────────────────────
//  StreamThread  (runs on a background thread)
// ─────────────────────────────────────────────
void MainFrame::StreamThread(uint64_t generation) {
    const std::string urlStr = m_streamUrl; // written by main thread before start

    auto fail = [this, generation](const wxString& msg) {
        m_running = false;
        PostToUi([generation, msg](MainFrame& self) {
            if (self.m_streamGeneration.load() != generation)
                return;
            self.UpdateStatus(msg, true);
            self.SetConnectedState(false);
        });
    };

    // ── Open input ───────────────────────────────
    // Allocate context first so we can install an interrupt callback that lets
    // StopStream() unblock any hanging av_read_frame / avformat_open_input call.
    AVFormatContext* fmtCtx = avformat_alloc_context();
    if (!fmtCtx) {
        fail("Could not allocate FFmpeg format context.");
        return;
    }
    fmtCtx->interrupt_callback.callback = ffmpegInterruptCb;
    fmtCtx->interrupt_callback.opaque   = &m_running;

    AVDictionary* opts = nullptr;
    // HTTP/MJPEG IO timeouts are in microseconds. rw_timeout is the generic
    // FFmpeg option; timeout is the HTTP protocol socket timeout.
    av_dict_set(&opts, "rw_timeout",      "5000000", 0);
    av_dict_set(&opts, "timeout",         "5000000", 0);
    av_dict_set(&opts, "analyzeduration", "500000",  0);
    av_dict_set(&opts, "probesize",       "500000",  0);

    int ret = avformat_open_input(&fmtCtx, urlStr.c_str(), nullptr, &opts);
    av_dict_free(&opts);

    if (ret < 0) {
        char errbuf[256];
        av_strerror(ret, errbuf, sizeof(errbuf));
#ifndef NDEBUG
        std::cerr << "[FlashView] Failed to open stream: " << errbuf << std::endl;
#endif
        fail(wxString::Format("Failed to open stream: %s", errbuf));
        return;
    }

    if (avformat_find_stream_info(fmtCtx, nullptr) < 0) {
        avformat_close_input(&fmtCtx);
        fail("Could not find stream info.");
        return;
    }

    // ── Find video stream ────────────────────────
    int videoStreamIdx = -1;
    for (unsigned i = 0; i < fmtCtx->nb_streams; i++) {
        if (fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            videoStreamIdx = (int)i;
            break;
        }
    }

    if (videoStreamIdx < 0) {
        avformat_close_input(&fmtCtx);
        fail("No video stream found in camera feed.");
        return;
    }

    // ── Open codec ───────────────────────────────
    AVCodecParameters* par   = fmtCtx->streams[videoStreamIdx]->codecpar;
    const AVCodec*     codec = avcodec_find_decoder(par->codec_id);
    if (!codec) {
        avformat_close_input(&fmtCtx);
        fail("Unsupported video codec.");
        return;
    }

    AVCodecContext* codecCtx = avcodec_alloc_context3(codec);
    if (!codecCtx) {
        avformat_close_input(&fmtCtx);
        fail("Could not allocate codec context.");
        return;
    }

    if (avcodec_parameters_to_context(codecCtx, par) < 0) {
        avcodec_free_context(&codecCtx);
        avformat_close_input(&fmtCtx);
        fail("Could not copy codec parameters.");
        return;
    }
    codecCtx->thread_count = 0; // auto

    if (avcodec_open2(codecCtx, codec, nullptr) < 0) {
        avcodec_free_context(&codecCtx);
        avformat_close_input(&fmtCtx);
        fail("Could not open codec.");
        return;
    }

    PostToUi([generation, urlStr](MainFrame& self) {
        if (self.m_streamGeneration.load() != generation)
            return;
        self.UpdateStatus(wxString::Format("Connected to %s", urlStr));
    });
#ifndef NDEBUG
    std::cout << "[FlashView] Connected to: " << urlStr << std::endl;
#endif

    // ── Decode loop ──────────────────────────────
    AVPacket* packet  = av_packet_alloc();
    AVFrame*  frame   = av_frame_alloc();
    SwsContext* swsCtx = nullptr;

    if (!packet || !frame) {
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&codecCtx);
        avformat_close_input(&fmtCtx);
        fail("Could not allocate decode buffers.");
        return;
    }

    int bufSize = 0;
    std::vector<uint8_t> buffer;

#ifndef NDEBUG
    int decodedCount = 0;
#endif
    while (m_running) {
        ret = av_read_frame(fmtCtx, packet);
        if (ret == AVERROR(EAGAIN)) { continue; }
        if (ret < 0) break;  // EOF, error, or interrupted

        if (packet->stream_index != videoStreamIdx) {
            av_packet_unref(packet);
            continue;
        }

        ret = avcodec_send_packet(codecCtx, packet);
        av_packet_unref(packet);
        if (ret < 0 && ret != AVERROR(EAGAIN)) continue; // skip undecodable packet

        while (avcodec_receive_frame(codecCtx, frame) == 0) {
            int w = frame->width;
            int h = frame->height;
            if (w <= 0 || h <= 0)
                continue;

            // Lazy-init sws
            swsCtx = sws_getCachedContext(swsCtx,
                w, h, (AVPixelFormat)frame->format,
                w, h, AV_PIX_FMT_RGB24,
                SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!swsCtx)
                continue;

            int newBufSize = av_image_get_buffer_size(AV_PIX_FMT_RGB24, w, h, 1);
            if (newBufSize <= 0)
                continue;

            if (newBufSize != bufSize) {
                try {
                    buffer.resize(static_cast<size_t>(newBufSize));
                } catch (const std::bad_alloc&) {
                    m_running = false;
                    break;
                }
                bufSize = newBufSize;
            }

            uint8_t* data[1]     = { buffer.data() };
            int      linesize[1] = { 3 * w };
            int scaled = sws_scale(swsCtx,
                      (const uint8_t* const*)frame->data, frame->linesize,
                      0, h, data, linesize);
            if (scaled != h)
                continue;

            wxImage img(w, h);
            if (!img.IsOk() || !img.GetData())
                continue;
            std::memcpy(img.GetData(), buffer.data(), static_cast<size_t>(newBufSize));

            {
                std::lock_guard<std::mutex> lock(m_frameMutex);
                m_pendingFrame = img;
            }
            m_hasNewFrame = true;
#ifndef NDEBUG
            decodedCount++;
            if ((decodedCount % 100) == 0)
                std::cout << "[FlashView] Decoded " << decodedCount << " frames" << std::endl;
#endif
        }
    }

    // ── Cleanup ──────────────────────────────────
    if (swsCtx)    sws_freeContext(swsCtx);
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&codecCtx);
    avformat_close_input(&fmtCtx);

    m_running = false;
    PostToUi([generation](MainFrame& self) {
        if (self.m_streamGeneration.load() != generation)
            return;
        self.UpdateStatus("Stream ended or disconnected.");
        self.m_frameTimer.Stop();
        self.ClearPendingFrame();
        self.SetConnectedState(false);
        self.m_fpsLabel->SetLabel("");
    });
}
