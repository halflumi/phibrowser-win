#ifndef PHIBROWSER_WIN_CLIENT_WODE_PASTE_AND_GO_H_
#define PHIBROWSER_WIN_CLIENT_WODE_PASTE_AND_GO_H_

#include <windows.h>

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "base/memory/raw_ptr_exclusion.h"
#include "base/values.h"
#include "chrome/browser/phinomenon/phi_framework/phi_framework_api.h"
#include "client/phi_ids.h"

namespace phi_client {
class PhiCoordinator;
}

namespace phi_client::wode {

std::wstring ReadBoundedClipboardText(HWND owner, bool allow_truncation);
std::vector<std::string> ParsePastedLinks(const std::wstring& text);

// Workaround for missing synchronous editable-focus query on PhiFramework in
// chrome.dll (e.g. RenderWidgetHostView::GetTextInputType !=
// TEXT_INPUT_TYPE_NONE):
// Blink handles standard editable Ctrl+Shift+V (Paste and Match Style) inside
// the renderer and only invokes PhiFrameworkDelegate::OnUnhandledPageKey when
// the page leaves the chord unhandled — which happens on non-editable pages,
// and also when a custom JS 'paste' listener calls preventDefault() and
// performs its own insertion. Without a synchronous framework check, this
// inspects activeElement across open shadow roots and same-origin/OOP iframes
// via an isolated-world DevTools session, navigating with the captured
// clipboard snapshot only when the focused target is positively non-editable
// and still holds the original focus and document.
// Caveats inherent to the page-first ABI: Blink dispatches a DOM 'paste' event
// before reporting the chord unhandled, and closed shadow roots cannot be
// inspected from an isolated world.
class PasteAndGoGuard : private phi_framework::PhiDevToolsClient {
 public:
  explicit PasteAndGoGuard(PhiCoordinator& coordinator);
  ~PasteAndGoGuard() override;

  PasteAndGoGuard(const PasteAndGoGuard&) = delete;
  PasteAndGoGuard& operator=(const PasteAndGoGuard&) = delete;

  void Init(phi_framework::PhiFramework* framework);
  void ForgetBrowser(BrowserId browser);
  void TriggerFromPage(BrowserId source_window);

 private:
  enum class Step : uint8_t {
    kTargets,
    kTree,
    kWorld,
    kEval,
    kFrameObj,
    kFrameDesc,
    kConfirmTree,
  };

  struct Message {
    uint64_t token = 0;
    uint64_t session = 0;
    std::string json;
    bool closed = false;
  };

  static LRESULT CALLBACK MsgWndProc(HWND hwnd,
                                     UINT msg,
                                     WPARAM wparam,
                                     LPARAM lparam);
  void OnDevToolsMessage(uint64_t session,
                         const char* json,
                         size_t length) override;
  void OnDevToolsSessionClosed(uint64_t session) override;
  void Pump();
  void Handle(const Message& message);
  void Send(Step step, const char* method, base::DictValue params = {});
  bool SwitchToFrameTarget(const std::string& frame_id);
  void CreateWorld(const std::string& frame_id);
  void EvaluateEditable(int context_id);
  void ConfirmRootDocument();
  bool TargetStillCurrent() const;
  void FinishPasteAndGo();
  void Cancel();
  void TearDown(bool close_browser = true);

  PhiCoordinator& coordinator_;
  RAW_PTR_EXCLUSION phi_framework::PhiFramework* framework_ = nullptr;
  HWND msg_hwnd_ = nullptr;
  uint64_t browser_session_ = 0;
  uint64_t page_session_ = 0;
  uint64_t root_page_session_ = 0;
  uint64_t next_token_ = 0;
  uint64_t token_ = 0;
  int next_command_ = 0;
  int command_ = 0;
  uint64_t command_session_ = 0;
  Step step_ = Step::kTargets;
  HWND shell_ = nullptr;
  HWND focus_hwnd_ = nullptr;
  BrowserId source_browser_;
  TabId source_tab_;
  BrowserId page_browser_;
  TabId page_tab_;
  BrowserId active_browser_;
  TabId active_tab_;
  std::string active_space_;
  std::string root_target_id_;
  std::string root_frame_id_;
  std::string root_loader_id_;
  std::string root_url_;
  std::wstring clipboard_raw_;
  std::map<std::string, std::string> iframe_targets_;
  int current_context_id_ = 0;
  int frame_depth_ = 0;
  std::deque<Message> messages_;
};

}  // namespace phi_client::wode

#endif  // PHIBROWSER_WIN_CLIENT_WODE_PASTE_AND_GO_H_
