#include "client/wode/mouse_gesture.h"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <set>
#include <string_view>
#include <utility>

#include "chrome/browser/phinomenon/phi_framework/phi_framework_api.h"
#include "chrome/browser/phinomenon/phi_framework/phi_window_snapshot.h"
#include "client/phi_coordinator.h"
#include "client/phi_shell_window.h"
#include "client/phi_surface_registry.h"
#include "client/phi_window_model.h"
#include "ui/base/win/phi_hosted_window.h"
#include "client/wode/background_tab_opener.h"

namespace phi_client::wode {

namespace {

constexpr wchar_t kCaptureClassName[] = L"PhiWodeMouseGestureCapture";
constexpr int kDragThresholdDip = 12;
constexpr int kReverseThresholdDip = 12;
constexpr double kMaxOffAxisRatio = 0.7;

MouseGesture* g_instance = nullptr;

int ScaleByDpi(int dip, int dpi) {
  return ::MulDiv(dip, dpi > 0 ? dpi : 96, 96);
}

constexpr ULONG_PTR kMiWpSignatureMask = 0xFFFFFF00u;
constexpr ULONG_PTR kMiWpSignature = 0xFF515700u;

bool IsMouseGeneratedMessage() {
  const LPARAM extra = ::GetMessageExtraInfo();
  return (static_cast<ULONG_PTR>(extra) & kMiWpSignatureMask) != kMiWpSignature;
}

bool IsButtonPress(UINT message) {
  switch (message) {
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_XBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDBLCLK:
    case WM_NCLBUTTONDOWN:
    case WM_NCRBUTTONDOWN:
    case WM_NCMBUTTONDOWN:
    case WM_NCXBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
    case WM_NCRBUTTONDBLCLK:
    case WM_NCMBUTTONDBLCLK:
    case WM_NCXBUTTONDBLCLK:
      return true;
    default:
      return false;
  }
}

bool IsChromiumContentHwnd(HWND hwnd) {
  if (!hwnd || !::IsWindow(hwnd)) {
    return false;
  }
  wchar_t cls[64] = {};
  return ::GetClassNameW(hwnd, cls, 64) > 0 &&
         ::wcsncmp(cls, L"Chrome_", 7) == 0;
}

bool IsPresentedShellContentHwnd(HWND shell, HWND target_hwnd) {
  for (HWND cur = target_hwnd; cur && cur != shell; cur = ::GetParent(cur)) {
    if (ui::win::GetPhiHostedShell(cur) == shell &&
        ui::win::IsPhiHostedWindowPresented(cur) && ::IsWindowVisible(cur)) {
      return true;
    }
  }
  return false;
}

TabId ResolveSplitPaneOrActive(phi_framework::PhiFramework* framework,
                               const PhiWindowModel& model,
                               BrowserId browser,
                               POINT screen_pt) {
  const phi_framework::TabSnapshot* active = model.ActiveTab(browser);
  if (!active) {
    return TabId();
  }
  if (!active->split_id.empty()) {
    if (const phi_framework::SplitSnapshot* split =
            model.FindSplit(browser, active->split_id)) {
      for (const TabId pane : split->tabs) {
        int left = 0, top = 0, right = 0, bottom = 0;
        if (framework->TabContentBoundsById(browser.value, pane.value, &left,
                                            &top, &right, &bottom)) {
          const RECT rc = {left, top, right, bottom};
          if (::PtInRect(&rc, screen_pt)) {
            return pane;
          }
        }
      }
    }
  }
  return active->id;
}

}  // namespace

MouseGesture::MouseGesture(PhiCoordinator& coordinator)
    : coordinator_(coordinator) {
  g_instance = this;
}

MouseGesture::~MouseGesture() {
  ResetSession(true);
  CancelPendingGesture();
  if (get_msg_hook_) {
    ::UnhookWindowsHookEx(get_msg_hook_);
    get_msg_hook_ = nullptr;
  }
  if (capture_hwnd_) {
    ::DestroyWindow(capture_hwnd_);
    capture_hwnd_ = nullptr;
  }
  if (g_instance == this) {
    g_instance = nullptr;
  }
}

void MouseGesture::Init(phi_framework::PhiFramework* framework) {
  framework_ = framework;
  link_resolver_.Init(framework);
  static const ATOM atom = [] {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &MouseGesture::CaptureWndProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kCaptureClassName;
    return ::RegisterClassExW(&wc);
  }();
  (void)atom;
  if (!capture_hwnd_) {
    capture_hwnd_ = ::CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kCaptureClassName, L"", WS_POPUP,
        0, 0, 0, 0, nullptr, nullptr, ::GetModuleHandleW(nullptr), this);
  }
  if (!get_msg_hook_) {
    get_msg_hook_ = ::SetWindowsHookExW(
        WH_GETMESSAGE, &MouseGesture::GetMsgHookProc, nullptr,
        ::GetCurrentThreadId());
  }
}

void MouseGesture::ForgetBrowser(BrowserId browser) {
  if (session_.active && (session_.source_browser == browser ||
                          session_.dest_browser == browser)) {
    ResetSession(true);
  }
  if (pending_gesture_ &&
      (pending_gesture_->source_browser == browser ||
       pending_gesture_->dest_browser == browser)) {
    CancelPendingGesture();
  }
}

// static
LRESULT CALLBACK MouseGesture::GetMsgHookProc(int code,
                                              WPARAM wparam,
                                              LPARAM lparam) {
  if (code == HC_ACTION && wparam == PM_REMOVE && g_instance &&
      !g_instance->replaying_) {
    auto* msg = reinterpret_cast<MSG*>(lparam);
    if (msg && g_instance->HandleGetMessage(msg)) {
      msg->message = WM_NULL;
      msg->wParam = 0;
      msg->lParam = 0;
    }
  }
  return ::CallNextHookEx(nullptr, code, wparam, lparam);
}

// static
LRESULT CALLBACK MouseGesture::CaptureWndProc(HWND hwnd,
                                              UINT msg,
                                              WPARAM wparam,
                                              LPARAM lparam) {
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    ::SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                        reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (msg == WM_NCDESTROY) {
    ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (auto* self = reinterpret_cast<MouseGesture*>(
          ::GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
    return self->HandleCaptureMessage(msg, wparam, lparam);
  }
  return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool MouseGesture::HandleGetMessage(MSG* msg) {
  const bool key_down =
      msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN;
  const bool wheel =
      msg->message == WM_MOUSEWHEEL || msg->message == WM_MOUSEHWHEEL;
  const bool button_press = IsButtonPress(msg->message);
  if (key_down || wheel || button_press) {
    CancelPendingGesture();
  }
  if (key_down && msg->wParam == VK_ESCAPE) {
    if (session_.active) {
      session_.dragging = true;
      session_.canceled = true;
      link_resolver_.Cancel(session_.lookup);
      suppress_next_context_menu_ = true;
      return true;
    }
  } else if (wheel ||
             (key_down && msg->wParam != VK_SHIFT &&
              msg->wParam != VK_CONTROL && msg->wParam != VK_MENU) ||
             button_press) {
    if (session_.active) {
      session_.dragging = true;
      session_.canceled = true;
      link_resolver_.Cancel(session_.lookup);
    }
  }

  if (suppress_next_context_menu_) {
    if (msg->message == WM_CONTEXTMENU && msg->lParam != -1) {
      suppress_next_context_menu_ = false;
      return true;
    }
    if (button_press) {
      suppress_next_context_menu_ = false;
    }
  }

  if (session_.active && msg->hwnd != capture_hwnd_) {
    if (button_press) {
      return true;
    }
    return false;
  }

  if (msg->message != WM_RBUTTONDOWN || session_.active || !capture_hwnd_) {
    return false;
  }
  if ((msg->wParam & (MK_LBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)) !=
      0) {
    return false;
  }
  if (!IsMouseGeneratedMessage() || !IsChromiumContentHwnd(msg->hwnd)) {
    return false;
  }

  POINT screen_pt = {GET_X_LPARAM(msg->lParam), GET_Y_LPARAM(msg->lParam)};
  ::ClientToScreen(msg->hwnd, &screen_pt);
  if (::WindowFromPoint(screen_pt) != msg->hwnd) {
    return false;
  }

  Session target;
  if (!ResolvePressTarget(msg->hwnd, screen_pt, &target)) {
    return false;
  }

  session_ = std::move(target);
  session_.active = true;
  session_.press_hwnd = msg->hwnd;
  session_.press_wparam = msg->wParam;
  session_.press_lparam = msg->lParam;
  session_.start_screen = screen_pt;
  session_.max_progress_screen = screen_pt;
  session_.checkpoint_screen = screen_pt;
  const UINT dpi = ::GetDpiForWindow(msg->hwnd);
  session_.dpi = dpi > 0 ? static_cast<int>(dpi) : 96;
  ::SetCapture(capture_hwnd_);
  if (::GetCapture() != capture_hwnd_) {
    session_ = Session{};
    return false;
  }
  session_.lookup = link_resolver_.Resolve(
      session_.source_browser, session_.source_tab, screen_pt,
      session_.content_bounds, session_.document_url,
      [this](uint64_t lookup, std::optional<std::string> url) {
        OnLinkResolved(lookup, std::move(url));
      });
  if (!session_.lookup) {
    ResetSession(true);
    return false;
  }
  return true;
}

LRESULT MouseGesture::HandleCaptureMessage(UINT msg,
                                           WPARAM wparam,
                                           LPARAM lparam) {
  if (msg == WM_CANCELMODE ||
      (msg == WM_CAPTURECHANGED &&
       reinterpret_cast<HWND>(lparam) != capture_hwnd_)) {
    ResetSession(msg == WM_CANCELMODE);
    CancelPendingGesture();
    return 0;
  }
  if (!session_.active) {
    return ::DefWindowProcW(capture_hwnd_, msg, wparam, lparam);
  }
  switch (msg) {
    case WM_MOUSEMOVE: {
      POINT pt = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      ::ClientToScreen(capture_hwnd_, &pt);
      UpdateDrag(pt);
      return 0;
    }
    case WM_RBUTTONUP: {
      POINT pt = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      ::ClientToScreen(capture_hwnd_, &pt);
      FinishRelease(pt, wparam);
      return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_XBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDBLCLK:
      session_.dragging = true;
      session_.canceled = true;
      link_resolver_.Cancel(session_.lookup);
      return 0;
    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
    case WM_XBUTTONUP:
      return 0;
    default:
      break;
  }
  return ::DefWindowProcW(capture_hwnd_, msg, wparam, lparam);
}

bool MouseGesture::ResolvePressTarget(HWND target_hwnd,
                                      POINT screen_pt,
                                      Session* target) const {
  if (!framework_) {
    return false;
  }
  const HWND root = ::GetAncestor(target_hwnd, GA_ROOT);
  if (!root || ::GetForegroundWindow() != root) {
    return false;
  }

  PhiSurfacePanel* hit_surface = nullptr;
  coordinator_.surfaces().ForEach([&](PhiSurfacePanel& panel) {
    if (!hit_surface && ::IsWindowVisible(panel.hwnd()) &&
        panel.ContainsWindow(target_hwnd)) {
      hit_surface = &panel;
    }
  });
  if (hit_surface) {
    target->source_browser = BrowserId{hit_surface->window_id()};
    target->source_tab =
        TabId{static_cast<int32_t>(hit_surface->surface_tab_id())};
    target->dest_browser = BrowserId{hit_surface->origin_window_id()};
    target->opener_tab =
        TabId{static_cast<int32_t>(hit_surface->origin_tab_id())};
    PhiShellWindow* origin_shell =
        coordinator_.registry().ControllerForBrowser(target->dest_browser);
    if (!origin_shell || origin_shell->is_agent() ||
        origin_shell->HostsAgentSpace() || origin_shell->AgentHoldsInput() ||
        origin_shell->active_browser_id() != target->dest_browser ||
        !target->opener_tab.valid()) {
      return false;
    }
  } else {
    PhiShellWindow* shell = PhiShellWindow::FromHwnd(root);
    if (!shell || shell->is_agent() || shell->HostsAgentSpace() ||
        shell->AgentHoldsInput() ||
        !IsPresentedShellContentHwnd(root, target_hwnd)) {
      return false;
    }
    target->source_browser = shell->active_browser_id();
    if (!target->source_browser.valid()) {
      return false;
    }
    target->source_tab = ResolveSplitPaneOrActive(
        framework_, coordinator_.window_model(), target->source_browser,
        screen_pt);
    target->dest_browser = target->source_browser;
    target->opener_tab = target->source_tab;
  }
  if (!target->source_tab.valid()) {
    return false;
  }

  const phi_framework::WindowSnapshotView* view =
      framework_->Snapshot(target->source_browser);
  bool found = false;
  if (view) {
    for (size_t i = 0; i < view->tab_count; ++i) {
      if (view->tabs[i].id == target->source_tab && !view->tabs[i].unloaded) {
        target->document_url = view->tabs[i].url;
        found = true;
        break;
      }
    }
  }
  if (!found) {
    return false;
  }
  int left = 0, top = 0, right = 0, bottom = 0;
  if (!framework_->TabContentBoundsById(target->source_browser.value,
                                       target->source_tab.value, &left, &top,
                                       &right, &bottom)) {
    return false;
  }
  target->content_bounds = RECT{left, top, right, bottom};
  return ::PtInRect(&target->content_bounds, screen_pt) != FALSE;
}

bool MouseGesture::PressTargetIsCurrent(const Session& target) const {
  if (!target.press_hwnd || !::IsWindow(target.press_hwnd)) {
    return false;
  }
  const HWND root = ::GetAncestor(target.press_hwnd, GA_ROOT);
  if (!root || ::GetForegroundWindow() != root) {
    return false;
  }
  PhiShellWindow* shell =
      coordinator_.registry().ControllerForBrowser(target.dest_browser);
  if (!shell || shell->is_agent() || shell->HostsAgentSpace() ||
      shell->AgentHoldsInput() ||
      shell->active_browser_id() != target.dest_browser) {
    return false;
  }
  if (target.source_browser != target.dest_browser) {
    PhiSurfacePanel* panel = coordinator_.surfaces().Find(target.source_browser);
    if (!panel || !::IsWindowVisible(panel->hwnd()) ||
        !panel->ContainsWindow(target.press_hwnd) ||
        panel->surface_tab_id() != target.source_tab.value ||
        panel->origin_window_id() != target.dest_browser.value ||
        panel->origin_tab_id() != target.opener_tab.value) {
      return false;
    }
  } else if (!IsPresentedShellContentHwnd(root, target.press_hwnd)) {
    return false;
  }

  const phi_framework::WindowSnapshotView* source =
      framework_->Snapshot(target.source_browser);
  bool found_source = false;
  if (source) {
    for (size_t i = 0; i < source->tab_count; ++i) {
      if (source->tabs[i].id == target.source_tab &&
          !source->tabs[i].unloaded &&
          target.document_url == source->tabs[i].url) {
        found_source = true;
        break;
      }
    }
  }
  if (!found_source) {
    return false;
  }
  if (target.source_browser != target.dest_browser) {
    const phi_framework::WindowSnapshotView* dest =
        framework_->Snapshot(target.dest_browser);
    const phi_framework::TabSnapshotView* opener = nullptr;
    const phi_framework::TabSnapshotView* active = nullptr;
    if (dest) {
      for (size_t i = 0; i < dest->tab_count; ++i) {
        if (dest->tabs[i].id == target.opener_tab) {
          opener = &dest->tabs[i];
        }
        if (dest->tabs[i].active) {
          active = &dest->tabs[i];
        }
      }
    }
    if (!opener || !active ||
        (opener->id != active->id &&
         (std::string_view(opener->split_id).empty() ||
          std::string_view(opener->split_id) != active->split_id))) {
      return false;
    }
  }
  int left = 0, top = 0, right = 0, bottom = 0;
  if (!framework_->TabContentBoundsById(target.source_browser.value,
                                       target.source_tab.value, &left, &top,
                                       &right, &bottom)) {
    return false;
  }
  const RECT bounds = {left, top, right, bottom};
  return ::EqualRect(&target.content_bounds, &bounds) != FALSE;
}

void MouseGesture::OnLinkResolved(uint64_t lookup,
                                 std::optional<std::string> url) {
  if (session_.active && session_.lookup == lookup) {
    session_.lookup_ready = true;
    session_.link_url = std::move(url);
    return;
  }
  if (!pending_gesture_ || pending_gesture_->lookup != lookup) {
    return;
  }
  Session finished = std::move(*pending_gesture_);
  pending_gesture_.reset();
  finished.link_url = std::move(url);
  CompleteGesture(finished);
}

void MouseGesture::CompleteGesture(const Session& finished) {
  if (finished.canceled || !finished.link_url || finished.link_url->empty() ||
      !PressTargetIsCurrent(finished)) {
    suppress_next_context_menu_ = false;
    return;
  }
  if (finished.first_direction == Direction::kRight) {
    ExecuteOpen(finished.dest_browser, finished.opener_tab, *finished.link_url,
                /*background=*/true);
  } else if (finished.first_direction == Direction::kDown) {
    ExecuteOpen(finished.dest_browser, finished.opener_tab, *finished.link_url,
                /*background=*/false);
  }
}

void MouseGesture::CancelPendingGesture() {
  if (pending_gesture_) {
    const uint64_t lookup = pending_gesture_->lookup;
    pending_gesture_.reset();
    suppress_next_context_menu_ = false;
    link_resolver_.Cancel(lookup);
  }
}

void MouseGesture::UpdateDrag(POINT screen_pt) {
  if (!session_.active) {
    return;
  }
  const long long total_dx = screen_pt.x - session_.start_screen.x;
  const long long total_dy = screen_pt.y - session_.start_screen.y;
  const long long threshold = ScaleByDpi(kDragThresholdDip, session_.dpi);

  if (!session_.dragging) {
    if (total_dx * total_dx + total_dy * total_dy < threshold * threshold) {
      return;
    }
    session_.dragging = true;
    const double adx = std::abs(static_cast<double>(total_dx));
    const double ady = std::abs(static_cast<double>(total_dy));
    if (total_dx > 0 && ady <= adx * kMaxOffAxisRatio) {
      session_.first_direction = Direction::kRight;
    } else if (total_dy > 0 && adx <= ady * kMaxOffAxisRatio) {
      session_.first_direction = Direction::kDown;
    } else {
      session_.first_direction = Direction::kOther;
      session_.canceled = true;
    }
    session_.max_progress_screen = screen_pt;
    session_.checkpoint_screen = screen_pt;
    return;
  }

  if (session_.canceled) {
    return;
  }

  const int reverse_px = ScaleByDpi(kReverseThresholdDip, session_.dpi);
  const bool right = session_.first_direction == Direction::kRight;
  const long primary = right ? screen_pt.x : screen_pt.y;
  long& max_primary =
      right ? session_.max_progress_screen.x : session_.max_progress_screen.y;
  if (primary > max_primary) {
    max_primary = primary;
  } else if (max_primary - primary >= reverse_px) {
    session_.canceled = true;
    return;
  }

  const double total_fwd = static_cast<double>(right ? total_dx : total_dy);
  const double total_off =
      std::abs(static_cast<double>(right ? total_dy : total_dx));
  if (total_off - std::max(0.0, total_fwd) * kMaxOffAxisRatio >= reverse_px) {
    session_.canceled = true;
    return;
  }

  const long long seg_dx = screen_pt.x - session_.checkpoint_screen.x;
  const long long seg_dy = screen_pt.y - session_.checkpoint_screen.y;
  const double seg_fwd = static_cast<double>(right ? seg_dx : seg_dy);
  const double seg_off = std::abs(static_cast<double>(right ? seg_dy : seg_dx));
  if (seg_off - std::max(0.0, seg_fwd) * kMaxOffAxisRatio >=
      reverse_px * 0.75) {
    session_.canceled = true;
    return;
  }
  if (seg_dx * seg_dx + seg_dy * seg_dy >= threshold * threshold) {
    if (seg_fwd <= 0 || seg_off > seg_fwd * kMaxOffAxisRatio) {
      session_.canceled = true;
      return;
    }
    session_.checkpoint_screen = screen_pt;
  }
}

void MouseGesture::FinishRelease(POINT screen_pt, WPARAM up_wparam) {
  UpdateDrag(screen_pt);
  if (!session_.active) {
    return;
  }
  Session finished = std::move(session_);
  session_.lookup = 0;
  ResetSession(true);

  if (!finished.dragging) {
    link_resolver_.Cancel(finished.lookup);
    ReplayRightClick(finished, screen_pt, up_wparam);
    return;
  }

  suppress_next_context_menu_ = true;
  if (finished.canceled) {
    link_resolver_.Cancel(finished.lookup);
    return;
  }
  if (finished.lookup_ready) {
    CompleteGesture(finished);
  } else {
    pending_gesture_ = std::move(finished);
  }
}

void MouseGesture::ReplayRightClick(const Session& finished,
                                    POINT release_screen,
                                    WPARAM up_wparam) {
  if (!PressTargetIsCurrent(finished) ||
      ::WindowFromPoint(finished.start_screen) != finished.press_hwnd ||
      ::WindowFromPoint(release_screen) != finished.press_hwnd) {
    return;
  }
  replaying_ = true;
  POINT release_client = release_screen;
  ::ScreenToClient(finished.press_hwnd, &release_client);
  ::SendMessageW(finished.press_hwnd, WM_RBUTTONDOWN,
                 finished.press_wparam | MK_RBUTTON, finished.press_lparam);
  if (::IsWindow(finished.press_hwnd)) {
    ::SendMessageW(finished.press_hwnd, WM_RBUTTONUP,
                   up_wparam & ~static_cast<WPARAM>(MK_RBUTTON),
                   MAKELPARAM(release_client.x, release_client.y));
  }
  replaying_ = false;
}

void MouseGesture::ResetSession(bool release_capture) {
  const uint64_t lookup = session_.lookup;
  session_ = Session{};
  link_resolver_.Cancel(lookup);
  if (release_capture && capture_hwnd_ && ::GetCapture() == capture_hwnd_) {
    ::ReleaseCapture();
  }
}

void MouseGesture::ExecuteOpen(BrowserId dest_browser,
                               TabId opener_tab,
                               const std::string& url,
                               bool background) {
  if (!framework_ || !dest_browser.valid()) {
    return;
  }
  PhiShellWindow* shell =
      coordinator_.registry().ControllerForBrowser(dest_browser);
  if (!shell || shell->is_agent() || shell->HostsAgentSpace() ||
      shell->AgentHoldsInput()) {
    return;
  }

  if (background) {
    const TabId created =
        coordinator_.background_tab_opener().Open(dest_browser, opener_tab, url);
    if (created.valid() && created != opener_tab) {
      shell->OnUserOpenedLinkTab(dest_browser, created, opener_tab,
                                 std::string());
      coordinator_.background_tab_opener().Wake(dest_browser, created);
    }
    return;
  }

  std::set<int32_t> existing_ids;
  if (const phi_framework::WindowSnapshotView* before =
          framework_->Snapshot(dest_browser)) {
    for (size_t i = 0; i < before->tab_count; ++i) {
      existing_ids.insert(before->tabs[i].id.value);
    }
  }
  const TabId opened = framework_->OpenTab(dest_browser, url.c_str());
  if (opened.valid() && opened != opener_tab &&
      existing_ids.count(opened.value) == 0) {
    if (const phi_framework::WindowSnapshotView* after =
            framework_->Snapshot(dest_browser)) {
      for (size_t i = 0; i < after->tab_count; ++i) {
        if (after->tabs[i].id == opened) {
          shell->OnUserOpenedLinkTab(dest_browser, opened, opener_tab,
                                     std::string());
          break;
        }
      }
    }
  }
}

}  // namespace phi_client::wode
