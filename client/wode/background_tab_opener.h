#ifndef PHIBROWSER_WIN_CLIENT_WODE_BACKGROUND_TAB_OPENER_H_
#define PHIBROWSER_WIN_CLIENT_WODE_BACKGROUND_TAB_OPENER_H_

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "base/memory/raw_ptr_exclusion.h"
#include "chrome/browser/phinomenon/phi_framework/phi_framework_api.h"
#include "client/phi_ids.h"

namespace phi_client::wode {

// Workaround for missing PhiFramework::OpenBackgroundTab in chrome.dll:
// creates an unloaded background tab via RestoreTabs, then wakes its restored
// history entry in place by attaching/detaching its "tab" DevTools target.
class BackgroundTabOpener : private phi_framework::PhiDevToolsClient {
 public:
  BackgroundTabOpener();
  ~BackgroundTabOpener() override;

  BackgroundTabOpener(const BackgroundTabOpener&) = delete;
  BackgroundTabOpener& operator=(const BackgroundTabOpener&) = delete;

  void Init(phi_framework::PhiFramework* framework);
  void Shutdown();
  void ForgetBrowser(BrowserId browser);
  TabId Open(BrowserId browser, TabId opener_tab, const std::string& url);
  size_t OpenList(BrowserId browser, const std::vector<std::string>& urls);
  void Wake(BrowserId browser, TabId tab);

 private:
  struct PendingWake {
    BrowserId browser;
    TabId tab;
  };

  static LRESULT CALLBACK MsgWndProc(HWND hwnd,
                                     UINT msg,
                                     WPARAM wparam,
                                     LPARAM lparam);

  void OnDevToolsMessage(uint64_t session_id,
                         const char* json,
                         size_t length) override;
  void OnDevToolsSessionClosed(uint64_t session_id) override;

  void ProcessListQueue();
  void RefreshScope();
  void FlushClosedSessions();

  RAW_PTR_EXCLUSION phi_framework::PhiFramework* framework_ = nullptr;
  HWND msg_hwnd_ = nullptr;
  uint64_t cdp_session_ = 0;
  int next_cdp_id_ = 1;
  std::map<int, PendingWake> pending_get_targets_;
  std::map<int, PendingWake> pending_attach_;
  std::vector<uint64_t> stale_sessions_;
  std::deque<PendingWake> list_queue_;
  uint64_t next_list_wake_ = 0;
};

}  // namespace phi_client::wode

#endif  // PHIBROWSER_WIN_CLIENT_WODE_BACKGROUND_TAB_OPENER_H_
