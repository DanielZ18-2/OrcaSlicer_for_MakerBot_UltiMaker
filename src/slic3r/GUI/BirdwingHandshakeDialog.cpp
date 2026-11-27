// MakerBot / UltiMaker Fork - Orca Slicer 2.4
// BirdwingHandshakeDialog.cpp

#include "BirdwingHandshakeDialog.hpp"
#include "slic3r/Utils/MakerbotLink.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"

#include <wx/sizer.h>
#include <wx/button.h>
#include <wx/statbmp.h>

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>

#include "libslic3r/Utils.hpp"   // resources_dir()

namespace Slic3r {
namespace GUI {

BirdwingHandshakeDialog::BirdwingHandshakeDialog(wxWindow* parent,
                                                 const MakerbotLink& link)
    : wxDialog(parent, wxID_ANY,
               _L("MakerBot - Authorize Connection"),
               wxDefaultPosition, wxSize(480, 380),
               wxDEFAULT_DIALOG_STYLE | wxSTAY_ON_TOP)
    , m_link(link)
    , m_timer(this)
{
    SetFont(wxGetApp().normal_font());

    // -- Animated GIF ---------------------------------------------------------
    const boost::filesystem::path gif_path =
        boost::filesystem::path(Slic3r::resources_dir()) /
        "profiles" / "MakerBot" / "makerbot_birdwing_handshake.gif";

    m_anim = new wxAnimationCtrl(this, wxID_ANY, wxNullAnimation,
                                  wxDefaultPosition, wxSize(300, 180));
    if (boost::filesystem::exists(gif_path) &&
        m_anim->LoadFile(wxString::FromUTF8(gif_path.string()), wxANIMATION_TYPE_GIF))
        m_anim->Play();
    else
        m_anim->Hide();

    // -- Status + Countdown ----------------------------------------------------
    m_status = new wxStaticText(this, wxID_ANY,
        _L("Please confirm the connection on your MakerBot printer:\n"
           "press the controller wheel (Birdwing printers such as the Replicator+ or Z18)\n"
           "or confirm on the touchscreen (Method, Method X)."),
        wxDefaultPosition, wxDefaultSize, wxALIGN_CENTRE_HORIZONTAL);
    m_status->SetFont(m_status->GetFont().MakeLarger());
    m_status->Wrap(440);

    m_counter = new wxStaticText(this, wxID_ANY, "120",
                                  wxDefaultPosition, wxDefaultSize,
                                  wxALIGN_CENTRE_HORIZONTAL);
    {
        wxFont f = m_counter->GetFont();
        f.SetPointSize(f.GetPointSize() + 10);
        f.SetWeight(wxFONTWEIGHT_BOLD);
        m_counter->SetFont(f);
    }
    auto* seconds_label = new wxStaticText(this, wxID_ANY, _L("seconds remaining"),
                                            wxDefaultPosition, wxDefaultSize,
                                            wxALIGN_CENTRE_HORIZONTAL);

    auto* cancel_btn = new wxButton(this, wxID_CANCEL, _L("Cancel"));

    auto* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->AddSpacer(12);
    if (m_anim->IsShown())
        sizer->Add(m_anim,    0, wxALIGN_CENTER | wxALL, 8);
    sizer->Add(m_status,      0, wxALIGN_CENTER | wxLEFT | wxRIGHT, 16);
    sizer->AddSpacer(16);
    sizer->Add(m_counter,     0, wxALIGN_CENTER);
    sizer->Add(seconds_label, 0, wxALIGN_CENTER);
    sizer->AddSpacer(16);
    sizer->Add(cancel_btn,    0, wxALIGN_CENTER | wxBOTTOM, 12);
    SetSizerAndFit(sizer);

    Bind(wxEVT_TIMER, &BirdwingHandshakeDialog::on_timer, this);
    // Once paired, the printer holds the pair already: leaving during the
    // success text - Cancel, Escape or closing the window - keeps it and
    // ends with wxID_OK, so the caller stores the token.
    auto finish_paired = [this]() {
        stop_auth();
        m_closing = false;
        EndModal(wxID_OK);
    };
    Bind(wxEVT_BUTTON, [this, finish_paired](wxCommandEvent& e) {
        if (m_closing && IsModal())
            finish_paired();
        else
            e.Skip();
    }, wxID_CANCEL);
    Bind(wxEVT_CLOSE_WINDOW, [this, finish_paired](wxCloseEvent& e) {
        if (m_closing && IsModal()) {
            finish_paired();
            return;
        }
        stop_auth();
        e.Skip();
    });

    start_auth();
}

BirdwingHandshakeDialog::~BirdwingHandshakeDialog()
{
    stop_auth();
}

void BirdwingHandshakeDialog::start_auth()
{
    m_seconds_left = 120;
    m_stop = false;
    m_timer.Start(1000);

    auto alive = m_alive;  // shared ownership
    // The thread is detached when the dialog closes and may wait two more
    // minutes for the printer. It works on its own copy of the link, and
    // looks at alive before anything of the dialog: the dialog and the link
    // it was given may be gone by then.
    auto link = std::make_shared<MakerbotLink>(m_link);
    m_thread = std::thread([this, alive, link] {
        std::string result;
        const auto status = link->birdwing_authorize(result, 120);
        if (!*alive)
            return;
        const bool ok = (status == MakerbotLink::BirdwingAuthResult::Success);
        wxTheApp->CallAfter([this, alive, ok, result] {
            if (*alive)            // dialog still alive?
                on_auth_result(ok, result);
        });
    });
}

void BirdwingHandshakeDialog::stop_auth()
{
    m_stop = true;
    *m_alive = false;     // invalidate before detach
    m_timer.Stop();
    if (m_thread.joinable())
        m_thread.detach(); // never block UI - SSL read times out on its own
    if (m_anim) m_anim->Stop();
}

void BirdwingHandshakeDialog::on_timer(wxTimerEvent&)
{
    if (m_closing) {
        m_closing = false;
        if (IsModal())
            EndModal(wxID_OK);
        return;
    }
    --m_seconds_left;
    m_counter->SetLabel(wxString::Format("%d", m_seconds_left));

    if (m_seconds_left <= 0) {
        stop_auth();
        m_status->SetLabel(_L("Timeout - the printer did not respond.\n"
                              "Please try again and confirm on the printer within 120 seconds."));
        m_status->SetForegroundColour(wxColour(220, 60, 60));
        m_status->Refresh();
    }
}

void BirdwingHandshakeDialog::on_auth_result(bool success,
                                              const std::string& token_or_error)
{
    stop_auth();
    if (success) {
        m_token = token_or_error;
        m_status->SetLabel(_L("Connection authorized!\n"
                              "Orca Slicer is now paired with your MakerBot."));
        m_status->SetForegroundColour(wxColour(0, 160, 80));
        m_status->Refresh();
        m_status->Update();   // force immediate repaint of the success message
        // Close after a short delay WITHOUT blocking the GUI thread, so the
        // success message is actually painted. wxMilliSleep() here froze the
        // event loop and the message never rendered.
        // The dialog's own timer does it: a timer created here deleted itself,
        // and with it the handler that was still running, before it read the
        // dialog. A member timer also dies with the dialog when the user
        // closes it during these 1.5 s.
        m_closing = true;
        m_timer.StartOnce(1500);
    } else {
        m_status->SetLabel(wxString::FromUTF8(token_or_error));
        m_status->SetForegroundColour(wxColour(220, 60, 60));
        m_status->Wrap(440);
        m_status->Refresh();
    }
}

} // namespace GUI
} // namespace Slic3r
