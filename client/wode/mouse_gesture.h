#ifndef PHIBROWSER_WIN_CLIENT_WODE_MOUSE_GESTURE_H_
#define PHIBROWSER_WIN_CLIENT_WODE_MOUSE_GESTURE_H_

#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>

#include "base/memory/raw_ptr_exclusion.h"
#include "client/phi_ids.h"
#include "client/wode/background_tab_opener.h"
#include "client/wode/link_target_resolver.h"

namespace phi_framework {
class PhiFramework;
}

namespace phi_client {
class PhiCoordinator;
}

namespace phi_client::wode {

// Workaround for missing page mouse-event hooks on PhiFramework: intercepts
// right-button drags via WH_GETMESSAGE and a hidden capture HWND.
class MouseGesture {
 public:
  explicit MouseGesture(PhiCoordinator& coordinator);
  ~MouseGesture();

  MouseGesture(const MouseGesture&) = delete;
  MouseGesture& operator=(const MouseGesture&) = delete;

  void Init(phi_framework::PhiFramework* framework);
  void ForgetBrowser(BrowserId browser);

 private:
  enum class Direction : uint8_t { kNone, kRight, kDown, kOther };

  struct Session {
    bool active = false;
    bool dragging = false;
    bool canceled = false;
    bool lookup_ready = false;
    uint64_t lookup = 0;
    HWND press_hwnd = nullptr;
    WPARAM press_wparam = 0;
    LPARAM press_lparam = 0;
    POINT start_screen{};
    POINT max_progress_screen{};
    POINT checkpoint_screen{};
    RECT content_bounds{};
    int dpi = 96;
    Direction first_direction = Direction::kNone;
    BrowserId source_browser;
    TabId source_tab;
    BrowserId dest_browser;
    TabId opener_tab;
    std::string document_url;
    std::optional<std::string> link_url;
  };

  static LRESULT CALLBACK GetMsgHookProc(int code,
                                         WPARAM wparam,
                                         LPARAM lparam);
  static LRESULT CALLBACK CaptureWndProc(HWND hwnd,
                                         UINT msg,
                                         WPARAM wparam,
                                         LPARAM lparam);

  bool HandleGetMessage(MSG* msg);
  LRESULT HandleCaptureMessage(UINT msg, WPARAM wparam, LPARAM lparam);

  bool ResolvePressTarget(HWND target_hwnd,
                          POINT screen_pt,
                          Session* target) const;
  bool PressTargetIsCurrent(const Session& target) const;
  void OnLinkResolved(uint64_t lookup, std::optional<std::string> url);
  void CompleteGesture(const Session& finished);
  void CancelPendingGesture();

  void UpdateDrag(POINT screen_pt);
  void FinishRelease(POINT screen_pt, WPARAM up_wparam);
  void ReplayRightClick(const Session& finished,
                        POINT release_screen,
                        WPARAM up_wparam);
  void ResetSession(bool release_capture);

  void ExecuteOpen(BrowserId dest_browser,
                   TabId opener_tab,
                   const std::string& url,
                   bool background);

  PhiCoordinator& coordinator_;
  RAW_PTR_EXCLUSION phi_framework::PhiFramework* framework_ = nullptr;
  LinkTargetResolver link_resolver_;
  BackgroundTabOpener background_opener_;
  HWND capture_hwnd_ = nullptr;
  HHOOK get_msg_hook_ = nullptr;
  Session session_;
  std::optional<Session> pending_gesture_;
  bool replaying_ = false;
  bool suppress_next_context_menu_ = false;
};

}  // namespace phi_client::wode

#endif  // PHIBROWSER_WIN_CLIENT_WODE_MOUSE_GESTURE_H_
