#include "App.h"
#include "MainFrame.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#endif

wxIMPLEMENT_APP(App);

bool App::OnInit() {
    if (!wxApp::OnInit()) return false;

#ifdef _WIN32
    WSADATA wsaData{};
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        wxMessageBox("Failed to initialize Winsock.", "FlashView",
                     wxOK | wxICON_ERROR);
        return false;
    }
#endif

    wxInitAllImageHandlers();
    SetAppName("FlashView");
    SetAppDisplayName("FlashView");

    MainFrame* frame = new MainFrame();
    frame->Show(true);
    return true;
}

int App::OnExit() {
#ifdef _WIN32
    WSACleanup();
#endif
    return wxApp::OnExit();
}
