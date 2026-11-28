#ifndef PHIBROWSER_WIN_CLIENT_WODE_LINK_TARGET_RESOLVER_H_
#define PHIBROWSER_WIN_CLIENT_WODE_LINK_TARGET_RESOLVER_H_

#include <windows.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>

#include "base/memory/raw_ptr_exclusion.h"
#include "base/values.h"
#include "chrome/browser/phinomenon/phi_framework/phi_framework_api.h"
#include "client/phi_ids.h"

namespace phi_client::wode {

// Workaround for missing point-based link hit-test on PhiFramework in
// chrome.dll (OnTargetURLChanged is async hover text, window-scoped, and
// keyboard-affected): resolves the link at the press point via DevTools.
class LinkTargetResolver : private phi_framework::PhiDevToolsClient {
 public:
  using Reply = std::function<void(uint64_t, std::optional<std::string>)>;

  LinkTargetResolver();
  ~LinkTargetResolver() override;
  LinkTargetResolver(const LinkTargetResolver&) = delete;
  LinkTargetResolver& operator=(const LinkTargetResolver&) = delete;

  void Init(phi_framework::PhiFramework* framework);
  uint64_t Resolve(BrowserId source_browser, TabId source_tab,
                   POINT original_screen, RECT captured_bounds,
                   const std::string& source_document_url, Reply reply);
  void Cancel(uint64_t token);

 private:
  enum class Step { kTargets, kTree, kRootWorld, kMetrics, kHit,
                    kHitWorld, kNode, kAnchor, kVerify, kVerifyMetrics };
  struct Frame {
    std::string loader;
    std::string url;
  };
  struct Message {
    uint64_t token;
    uint64_t session;
    std::string json;
    bool closed;
  };
  struct Completion {
    uint64_t token;
    Reply reply;
    std::optional<std::string> result;
  };

  static LRESULT CALLBACK MsgWndProc(HWND, UINT, WPARAM, LPARAM);
  void OnDevToolsMessage(uint64_t, const char*, size_t) override;
  void OnDevToolsSessionClosed(uint64_t) override;
  void Pump();
  void Handle(const Message& message);
  void Send(Step step, const char* method, base::DictValue params = {});
  void CreateWorld(const std::string& frame, Step step);
  void ResolveNode(int context);
  bool BoundsCurrent() const;
  bool ReadTree(const base::DictValue& tree,
                std::map<std::string, Frame>& frames) const;
  void Finish(std::optional<std::string> result);
  void TearDown(bool close_browser = true);

  RAW_PTR_EXCLUSION phi_framework::PhiFramework* framework_ = nullptr;
  HWND msg_hwnd_ = nullptr;
  uint64_t browser_session_ = 0;
  uint64_t page_session_ = 0;
  uint64_t next_token_ = 0;
  uint64_t token_ = 0;
  int next_command_ = 0;
  int command_ = 0;
  uint64_t command_session_ = 0;
  Step step_ = Step::kTargets;
  BrowserId browser_;
  TabId tab_;
  POINT point_ = {};
  RECT bounds_ = {};
  std::string document_url_;
  Reply reply_;
  std::map<std::string, Frame> frames_;
  std::string root_frame_;
  std::string hit_frame_;
  int root_context_ = 0;
  int backend_node_ = 0;
  base::DictValue metrics_;
  std::optional<std::string> result_;
  std::deque<Message> messages_;
  std::deque<Completion> completions_;
};

}

#endif
