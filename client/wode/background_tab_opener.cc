#include "client/wode/background_tab_opener.h"

#include <algorithm>
#include <string_view>

#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/values.h"
#include "chrome/browser/phinomenon/phi_framework/phi_window_snapshot.h"

namespace phi_client::wode {

namespace {

constexpr wchar_t kMsgClassName[] = L"PhiWodeBackgroundTabOpener";
constexpr UINT kMsgFlushCdp = WM_APP + 1;
constexpr UINT_PTR kListWakeTimer = 1;
constexpr uint64_t kListWakeIntervalMs = 5000;

}  // namespace

BackgroundTabOpener::BackgroundTabOpener() = default;

BackgroundTabOpener::~BackgroundTabOpener() {
  Shutdown();
}

void BackgroundTabOpener::Shutdown() {
  if (msg_hwnd_) {
    ::KillTimer(msg_hwnd_, kListWakeTimer);
    ::DestroyWindow(msg_hwnd_);
    msg_hwnd_ = nullptr;
  }
  list_queue_.clear();
  pending_get_targets_.clear();
  pending_attach_.clear();
  FlushClosedSessions();
  if (cdp_session_ && framework_) {
    const uint64_t session = cdp_session_;
    cdp_session_ = 0;
    framework_->CloseDevToolsSession(session);
  }
  FlushClosedSessions();
  framework_ = nullptr;
}

void BackgroundTabOpener::Init(phi_framework::PhiFramework* framework) {
  framework_ = framework;
  static const ATOM atom = [] {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &BackgroundTabOpener::MsgWndProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kMsgClassName;
    return ::RegisterClassExW(&wc);
  }();
  (void)atom;
  if (!msg_hwnd_) {
    msg_hwnd_ =
        ::CreateWindowExW(0, kMsgClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                          nullptr, ::GetModuleHandleW(nullptr), this);
  }
}

void BackgroundTabOpener::ForgetBrowser(BrowserId browser) {
  std::erase_if(list_queue_,
                [&](const PendingWake& wake) { return wake.browser == browser; });
  if (list_queue_.empty() && msg_hwnd_) {
    ::KillTimer(msg_hwnd_, kListWakeTimer);
  }
  std::erase_if(pending_get_targets_,
                [&](const auto& kv) { return kv.second.browser == browser; });
  std::erase_if(pending_attach_,
                [&](const auto& kv) { return kv.second.browser == browser; });
  RefreshScope();
}

TabId BackgroundTabOpener::Open(BrowserId browser,
                                TabId opener_tab,
                                const std::string& url) {
  if (!framework_) {
    return TabId();
  }
  const phi_framework::WindowSnapshotView* view = framework_->Snapshot(browser);
  if (!view || view->tab_count == 0) {
    return TabId();
  }
  const phi_framework::WindowSnapshot snapshot =
      phi_framework::ToOwnedSnapshot(*view);

  constexpr char kRestoreKey[] = "g";
  base::ListValue order;
  base::ListValue groups;
  for (const phi_framework::TabSnapshot& tab : snapshot.tabs) {
    base::DictValue live;
    live.Set("tabId", tab.id.value);
    order.Append(std::move(live));
    if (tab.id == opener_tab && tab.tag.empty() && !tab.group_id.empty()) {
      base::ListValue keys;
      keys.Append(kRestoreKey);
      base::DictValue group;
      group.Set("keys", std::move(keys));
      group.Set("id", tab.group_id);
      groups.Append(std::move(group));
    }
  }
  base::DictValue entry;
  entry.Set("key", kRestoreKey);
  entry.Set("url", url);
  entry.Set("title", "");
  order.Append(std::move(entry));

  std::string order_json;
  std::string groups_json;
  base::JSONWriter::Write(order, &order_json);
  base::JSONWriter::Write(groups, &groups_json);

  const char* reply_raw = framework_->RestoreTabs(
      browser.value, order_json.c_str(), groups_json.c_str(), "[]");
  std::optional<base::DictValue> reply = base::JSONReader::ReadDict(
      reply_raw ? reply_raw : "", base::JSON_PARSE_RFC);
  const std::optional<int> new_id =
      reply ? reply->FindInt(kRestoreKey) : std::nullopt;
  return new_id && *new_id > 0 ? TabId{*new_id} : TabId();
}

size_t BackgroundTabOpener::OpenList(
    BrowserId browser, const std::vector<std::string>& urls) {
  if (!framework_ || !msg_hwnd_ || !browser.valid() || urls.empty()) {
    return 0;
  }
  const phi_framework::WindowSnapshotView* view = framework_->Snapshot(browser);
  base::ListValue order;
  if (view) {
    for (size_t i = 0; i < view->tab_count; ++i) {
      base::DictValue live;
      live.Set("tabId", view->tabs[i].id.value);
      order.Append(std::move(live));
    }
  }
  std::vector<std::string> keys;
  for (size_t i = 0; i < urls.size(); ++i) {
    keys.push_back("list" + std::to_string(i));
    base::DictValue entry;
    entry.Set("key", keys.back());
    entry.Set("url", urls[i]);
    entry.Set("title", "");
    order.Append(std::move(entry));
  }
  std::string order_json;
  base::JSONWriter::Write(order, &order_json);
  const char* reply_raw = framework_->RestoreTabs(
      browser.value, order_json.c_str(), "[]", "[]");
  std::optional<base::DictValue> reply = base::JSONReader::ReadDict(
      reply_raw ? reply_raw : "", base::JSON_PARSE_RFC);
  if (!reply) {
    return 0;
  }
  size_t opened = 0;
  for (const std::string& key : keys) {
    if (const std::optional<int> id = reply->FindInt(key); id && *id > 0) {
      list_queue_.push_back(PendingWake{browser, TabId{*id}});
      ++opened;
    }
  }
  ProcessListQueue();
  return opened;
}

void BackgroundTabOpener::ProcessListQueue() {
  ::KillTimer(msg_hwnd_, kListWakeTimer);
  while (!list_queue_.empty()) {
    const PendingWake wake = list_queue_.front();
    bool unloaded = false;
    if (const phi_framework::WindowSnapshotView* view =
            framework_->Snapshot(wake.browser)) {
      for (size_t i = 0; i < view->tab_count; ++i) {
        if (view->tabs[i].id == wake.tab) {
          unloaded = view->tabs[i].unloaded;
          break;
        }
      }
    }
    if (!unloaded) {
      list_queue_.pop_front();
      continue;
    }
    const uint64_t now = ::GetTickCount64();
    if (now < next_list_wake_) {
      ::SetTimer(msg_hwnd_, kListWakeTimer,
                 static_cast<UINT>(next_list_wake_ - now), nullptr);
      return;
    }
    list_queue_.pop_front();
    next_list_wake_ = now + kListWakeIntervalMs;
    Wake(wake.browser, wake.tab);
  }
}

void BackgroundTabOpener::Wake(BrowserId browser, TabId tab) {
  FlushClosedSessions();
  if (!cdp_session_ && framework_) {
    cdp_session_ = framework_->OpenDevToolsSession("", this);
  }
  if (!cdp_session_) {
    return;
  }
  const int req_id = next_cdp_id_++;
  pending_get_targets_[req_id] = PendingWake{browser, tab};
  RefreshScope();

  base::DictValue filter_entry;
  filter_entry.Set("type", "tab");
  base::ListValue filter;
  filter.Append(std::move(filter_entry));
  base::DictValue params;
  params.Set("filter", std::move(filter));
  base::DictValue msg;
  msg.Set("id", req_id);
  msg.Set("method", "Target.getTargets");
  msg.Set("params", std::move(params));

  std::string json;
  base::JSONWriter::Write(msg, &json);
  framework_->SendDevToolsMessage(cdp_session_, json.data(), json.size());
}

// static
LRESULT CALLBACK BackgroundTabOpener::MsgWndProc(HWND hwnd,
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
  if (msg == WM_TIMER && wparam == kListWakeTimer) {
    if (auto* self = reinterpret_cast<BackgroundTabOpener*>(
            ::GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
      self->ProcessListQueue();
    }
    return 0;
  }
  if (msg == kMsgFlushCdp) {
    if (auto* self = reinterpret_cast<BackgroundTabOpener*>(
            ::GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
      self->FlushClosedSessions();
    }
    return 0;
  }
  return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

void BackgroundTabOpener::RefreshScope() {
  if (!cdp_session_ || !framework_) {
    return;
  }
  std::vector<int64_t> windows;
  auto collect = [&](const std::map<int, PendingWake>& map) {
    for (const auto& [req_id, wake] : map) {
      if (std::find(windows.begin(), windows.end(), wake.browser.value) ==
          windows.end()) {
        windows.push_back(wake.browser.value);
      }
    }
  };
  collect(pending_get_targets_);
  collect(pending_attach_);
  framework_->SetDevToolsSessionScope(
      cdp_session_, windows.empty() ? nullptr : windows.data(),
      static_cast<int>(windows.size()));
}

void BackgroundTabOpener::OnDevToolsMessage(uint64_t session_id,
                                            const char* json,
                                            size_t length) {
  if (session_id != cdp_session_ || !framework_ || !json) {
    return;
  }
  std::optional<base::DictValue> message = base::JSONReader::ReadDict(
      std::string_view(json, length), base::JSON_PARSE_RFC);
  const std::optional<int> id = message ? message->FindInt("id") : std::nullopt;
  if (!id) {
    return;
  }

  if (auto it = pending_get_targets_.find(*id);
      it != pending_get_targets_.end()) {
    const PendingWake wake = it->second;
    pending_get_targets_.erase(it);

    bool still_unloaded = false;
    if (const phi_framework::WindowSnapshotView* view =
            framework_->Snapshot(wake.browser)) {
      for (size_t i = 0; i < view->tab_count; ++i) {
        if (view->tabs[i].id == wake.tab) {
          still_unloaded = view->tabs[i].unloaded;
          break;
        }
      }
    }
    if (!still_unloaded) {
      RefreshScope();
      return;
    }

    std::string matched_target;
    if (const base::DictValue* result = message->FindDict("result")) {
      if (const base::ListValue* infos = result->FindList("targetInfos")) {
        for (const base::Value& entry : *infos) {
          const base::DictValue* dict = entry.GetIfDict();
          const std::string* type = dict ? dict->FindString("type") : nullptr;
          const std::string* target_id =
              dict ? dict->FindString("targetId") : nullptr;
          if (type && *type == "tab" && target_id &&
              framework_->TabIdForCdpTarget(target_id->c_str()) ==
                  wake.tab.value) {
            matched_target = *target_id;
            break;
          }
        }
      }
    }
    if (matched_target.empty()) {
      RefreshScope();
      return;
    }

    const int attach_id = next_cdp_id_++;
    pending_attach_[attach_id] = wake;
    RefreshScope();

    base::DictValue params;
    params.Set("targetId", matched_target);
    params.Set("flatten", true);
    base::DictValue attach_msg;
    attach_msg.Set("id", attach_id);
    attach_msg.Set("method", "Target.attachToTarget");
    attach_msg.Set("params", std::move(params));
    std::string attach_json;
    base::JSONWriter::Write(attach_msg, &attach_json);
    framework_->SendDevToolsMessage(cdp_session_, attach_json.data(),
                                    attach_json.size());
    return;
  }

  if (auto it = pending_attach_.find(*id); it != pending_attach_.end()) {
    pending_attach_.erase(it);
    if (const base::DictValue* result = message->FindDict("result")) {
      if (const std::string* attached_session =
              result->FindString("sessionId")) {
        base::DictValue params;
        params.Set("sessionId", *attached_session);
        base::DictValue detach_msg;
        detach_msg.Set("id", next_cdp_id_++);
        detach_msg.Set("method", "Target.detachFromTarget");
        detach_msg.Set("params", std::move(params));
        std::string detach_json;
        base::JSONWriter::Write(detach_msg, &detach_json);
        framework_->SendDevToolsMessage(cdp_session_, detach_json.data(),
                                        detach_json.size());
      }
    }
    RefreshScope();
  }
}

void BackgroundTabOpener::OnDevToolsSessionClosed(uint64_t session_id) {
  stale_sessions_.push_back(session_id);
  if (session_id == cdp_session_) {
    cdp_session_ = 0;
    pending_get_targets_.clear();
    pending_attach_.clear();
  }
  if (msg_hwnd_ && ::IsWindow(msg_hwnd_)) {
    ::PostMessageW(msg_hwnd_, kMsgFlushCdp, 0, 0);
  }
}

void BackgroundTabOpener::FlushClosedSessions() {
  if (!framework_ || stale_sessions_.empty()) {
    return;
  }
  std::vector<uint64_t> closing;
  closing.swap(stale_sessions_);
  for (const uint64_t session : closing) {
    framework_->CloseDevToolsSession(session);
  }
}

}  // namespace phi_client::wode
