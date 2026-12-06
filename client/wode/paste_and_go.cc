#include "client/wode/paste_and_go.h"

#include <winhttp.h>

#include <algorithm>
#include <cwctype>
#include <cwchar>
#include <limits>
#include <utility>

#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/strings/utf_string_conversions.h"
#include "chrome/browser/phinomenon/phi_framework/phi_window_snapshot.h"
#include "client/phi_coordinator.h"
#include "client/phi_shell_window.h"
#include "client/phi_surface_registry.h"
#include "client/phi_window_model.h"

namespace phi_client::wode {
namespace {

constexpr wchar_t kWindowClass[] = L"PhiWodePasteAndGo";
constexpr UINT kPump = WM_APP + 1;
constexpr int kMaxFrameDepth = 8;
constexpr size_t kMaxClipboardChars = 64 * 1024;

constexpr char kProbeEditable[] = R"JS((() => {
  const nonText = new Set([
    'button', 'checkbox', 'color', 'file', 'hidden', 'image',
    'radio', 'range', 'reset', 'submit'
  ]);
  if (document.designMode === 'on') {
    return { state: 'editable' };
  }
  let root = document;
  while (root) {
    const el = root.activeElement;
    if (!el) {
      return { state: 'none' };
    }
    if (el.isContentEditable) {
      return { state: 'editable' };
    }
    if (el === document.body || el === document.documentElement) {
      return { state: 'none' };
    }
    if (el.shadowRoot && el.shadowRoot.activeElement) {
      root = el.shadowRoot;
      continue;
    }
    const tag = el.localName || '';
    if (tag === 'iframe' || tag === 'frame') {
      return { state: 'iframe' };
    }
    if (tag === 'embed' || tag === 'object') {
      return { state: 'editable' };
    }
    if (tag === 'textarea') {
      return { state: (el.disabled || el.readOnly) ? 'none' : 'editable' };
    }
    if (tag === 'input') {
      const type = (el.getAttribute('type') || 'text').toLowerCase().trim();
      if (nonText.has(type) || el.disabled || el.readOnly) {
        return { state: 'none' };
      }
      return { state: 'editable' };
    }
    return { state: 'none' };
  }
  return { state: 'none' };
})())JS";

constexpr char kResolveActiveFrame[] = R"JS((() => {
  let root = document;
  while (root) {
    const el = root.activeElement;
    if (!el) return null;
    if (el.shadowRoot && el.shadowRoot.activeElement) {
      root = el.shadowRoot;
      continue;
    }
    if (el.localName === 'iframe' || el.localName === 'frame') {
      return el;
    }
    return null;
  }
  return null;
})())JS";

bool ReadRootFrameInfo(const base::DictValue& result,
                       std::string* frame_id,
                       std::string* loader_id,
                       std::string* url) {
  const auto* tree = result.FindDict("frameTree");
  const auto* frame = tree ? tree->FindDict("frame") : nullptr;
  const auto* id = frame ? frame->FindString("id") : nullptr;
  const auto* loader = frame ? frame->FindString("loaderId") : nullptr;
  const auto* doc_url = frame ? frame->FindString("url") : nullptr;
  if (!id || id->empty() || !doc_url) {
    return false;
  }
  *frame_id = *id;
  *loader_id = loader ? *loader : std::string();
  *url = *doc_url;
  if (const auto* fragment = frame->FindString("urlFragment")) {
    *url += *fragment;
  }
  return true;
}

}  // namespace

std::wstring ReadBoundedClipboardText(HWND owner, bool allow_truncation) {
  std::wstring text;
  if (::OpenClipboard(owner)) {
    if (HANDLE data = ::GetClipboardData(CF_UNICODETEXT)) {
      const SIZE_T bytes = ::GlobalSize(data);
      const size_t max_chars =
          std::min<size_t>(bytes / sizeof(wchar_t), kMaxClipboardChars + 1);
      if (max_chars > 0) {
        if (const wchar_t* chars =
                static_cast<const wchar_t*>(::GlobalLock(data))) {
          const wchar_t* nul = std::wmemchr(chars, L'\0', max_chars);
          const size_t len = nul ? static_cast<size_t>(nul - chars)
                                 : std::min(max_chars, kMaxClipboardChars);
          if (nul || allow_truncation) {
            text.assign(chars, len);
          }
          ::GlobalUnlock(data);
        }
      }
    }
    ::CloseClipboard();
  }
  return text;
}

std::vector<std::string> ParsePastedLinks(const std::wstring& text) {
  std::vector<std::string> urls;
  size_t start = 0;
  while (start < text.size()) {
    const size_t end = text.find_first_of(L"\r\n", start);
    std::wstring line = text.substr(
        start, end == std::wstring::npos ? end : end - start);
    const size_t first = line.find_first_not_of(L" \t\v\f");
    if (first == std::wstring::npos) {
      line.clear();
    } else {
      const size_t last = line.find_last_not_of(L" \t\v\f");
      line = line.substr(first, last - first + 1);
    }
    if (!line.empty()) {
      if (std::any_of(line.begin(), line.end(), [](wchar_t c) {
            return std::iswspace(c) || std::iswcntrl(c);
          })) {
        return {};
      }
      URL_COMPONENTS parts = {};
      parts.dwStructSize = sizeof(parts);
      parts.dwSchemeLength = static_cast<DWORD>(-1);
      parts.dwHostNameLength = static_cast<DWORD>(-1);
      if (!::WinHttpCrackUrl(line.c_str(), static_cast<DWORD>(line.size()),
                             0, &parts) ||
          (parts.nScheme != INTERNET_SCHEME_HTTP &&
           parts.nScheme != INTERNET_SCHEME_HTTPS) ||
          !parts.dwHostNameLength) {
        return {};
      }
      urls.push_back(base::WideToUTF8(line));
    }
    if (end == std::wstring::npos) {
      break;
    }
    start = end + 1;
  }
  return urls.size() >= 2 ? urls : std::vector<std::string>();
}

PasteAndGoGuard::PasteAndGoGuard(PhiCoordinator& coordinator)
    : coordinator_(coordinator) {}

PasteAndGoGuard::~PasteAndGoGuard() {
  Cancel();
  TearDown(true);
  if (msg_hwnd_) {
    ::DestroyWindow(msg_hwnd_);
    msg_hwnd_ = nullptr;
  }
}

void PasteAndGoGuard::Init(phi_framework::PhiFramework* framework) {
  framework_ = framework;
  static const ATOM atom = [] {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &PasteAndGoGuard::MsgWndProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kWindowClass;
    return ::RegisterClassExW(&wc);
  }();
  (void)atom;
  if (!msg_hwnd_) {
    msg_hwnd_ = ::CreateWindowExW(
        0, kWindowClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
        ::GetModuleHandleW(nullptr), this);
  }
}

void PasteAndGoGuard::ForgetBrowser(BrowserId browser) {
  if (token_ && (browser == source_browser_ || browser == page_browser_ ||
                 browser == active_browser_)) {
    Cancel();
  }
}

void PasteAndGoGuard::TriggerFromPage(BrowserId source_window) {
  if (!framework_ || !msg_hwnd_ || !source_window.valid()) {
    return;
  }
  const HWND focus = ::GetFocus();
  if (!focus || !::IsWindow(focus)) {
    return;
  }
  PhiShellWindow* controller =
      coordinator_.registry().ControllerForBrowser(source_window);
  bool source_is_reader = false;
  if (!controller) {
    PhiSurfacePanel* panel = coordinator_.surfaces().Find(source_window);
    if (!panel || !::IsWindowVisible(panel->hwnd()) ||
        !panel->ContainsWindow(focus)) {
      return;
    }
    source_is_reader = panel->kind() == SidebarSurface::kReader;
    controller = coordinator_.registry().ControllerForBrowser(
        BrowserId{panel->origin_window_id()});
  }
  if (!controller || controller->is_agent() || controller->HostsAgentSpace() ||
      controller->AgentHoldsInput()) {
    return;
  }
  const HWND shell = controller->shell_hwnd();
  if (!shell || ::GetForegroundWindow() != shell ||
      ::GetAncestor(focus, GA_ROOT) != shell ||
      controller->OmniboxHasFocusOrFloating()) {
    return;
  }
  const BrowserId page_browser = controller->PageCommandBrowser();
  const TabId page_tab = controller->PageCommandTab();
  if (!page_browser.valid() || !page_tab.valid()) {
    return;
  }
  TabId source_tab;
  if (source_window == page_browser) {
    source_tab = page_tab;
  } else if (PhiSurfacePanel* panel =
                 coordinator_.surfaces().Find(source_window)) {
    if (panel->surface_tab_id() > 0) {
      source_tab = TabId{static_cast<int32_t>(panel->surface_tab_id())};
    }
  }
  if (!source_tab.valid() && !source_is_reader) {
    if (const phi_framework::TabSnapshot* active =
            coordinator_.window_model().ActiveTab(source_window)) {
      source_tab = active->id;
    }
  }
  const std::wstring raw = ReadBoundedClipboardText(shell, false);
  if (raw.empty()) {
    return;
  }
  if (source_is_reader) {
    // Reader View renders a distilled chrome-extension article with no user
    // text inputs and no normal "page" CDP target; commit synchronously.
    controller->PasteAndGoText(raw);
    return;
  }
  if (!source_tab.valid()) {
    return;
  }

  Cancel();
  TearDown(false);
  if (!browser_session_) {
    browser_session_ = framework_->OpenDevToolsSession(nullptr, this);
  }
  if (!browser_session_) {
    return;
  }
  const int64_t scope = source_window.value;
  framework_->SetDevToolsSessionScope(browser_session_, &scope, 1);
  do {
    ++next_token_;
  } while (!next_token_);
  token_ = next_token_;
  shell_ = shell;
  focus_hwnd_ = focus;
  source_browser_ = source_window;
  source_tab_ = source_tab;
  page_browser_ = page_browser;
  page_tab_ = page_tab;
  active_browser_ = controller->active_browser_id();
  active_tab_ = controller->active_tab_id();
  active_space_ = controller->active_space();
  root_target_id_.clear();
  root_frame_id_.clear();
  root_loader_id_.clear();
  root_url_.clear();
  clipboard_raw_ = raw;
  iframe_targets_.clear();
  current_context_id_ = 0;
  frame_depth_ = 0;
  if (!::SetTimer(msg_hwnd_, static_cast<UINT_PTR>(token_), 1000, nullptr)) {
    Cancel();
    return;
  }
  base::DictValue page_filter;
  page_filter.Set("type", "page");
  page_filter.Set("exclude", false);
  base::DictValue iframe_filter;
  iframe_filter.Set("type", "iframe");
  iframe_filter.Set("exclude", false);
  base::DictValue exclude;
  exclude.Set("exclude", true);
  base::ListValue filter;
  filter.Append(std::move(page_filter));
  filter.Append(std::move(iframe_filter));
  filter.Append(std::move(exclude));
  base::DictValue params;
  params.Set("filter", std::move(filter));
  Send(Step::kTargets, "Target.getTargets", std::move(params));
}

bool PasteAndGoGuard::TargetStillCurrent() const {
  if (!shell_ || !::IsWindow(shell_) || ::GetForegroundWindow() != shell_ ||
      !focus_hwnd_ || ::GetFocus() != focus_hwnd_) {
    return false;
  }
  PhiShellWindow* controller = PhiShellWindow::FromHwnd(shell_);
  if (!controller || controller->is_agent() || controller->HostsAgentSpace() ||
      controller->AgentHoldsInput() ||
      controller->OmniboxHasFocusOrFloating()) {
    return false;
  }
  if (!framework_ || !framework_->IsPageFocused(source_browser_.value)) {
    return false;
  }
  return controller->active_space() == active_space_ &&
         controller->active_browser_id() == active_browser_ &&
         controller->active_tab_id() == active_tab_ &&
         controller->PageCommandBrowser() == page_browser_ &&
         controller->PageCommandTab() == page_tab_;
}

void PasteAndGoGuard::ConfirmRootDocument() {
  if (root_page_session_ && page_session_ != root_page_session_) {
    const uint64_t child_session = std::exchange(page_session_, root_page_session_);
    root_page_session_ = 0;
    if (child_session && framework_) {
      framework_->CloseDevToolsSession(child_session);
    }
  } else {
    root_page_session_ = 0;
  }
  if (!page_session_) {
    Cancel();
    return;
  }
  Send(Step::kConfirmTree, "Page.getFrameTree");
}

void PasteAndGoGuard::FinishPasteAndGo() {
  if (!TargetStillCurrent()) {
    Cancel();
    return;
  }
  const HWND shell = shell_;
  const std::wstring text = clipboard_raw_;
  Cancel();
  if (PhiShellWindow* controller = PhiShellWindow::FromHwnd(shell)) {
    controller->PasteAndGoText(text);
  }
}

void PasteAndGoGuard::Cancel() {
  if (!token_) {
    return;
  }
  ::KillTimer(msg_hwnd_, static_cast<UINT_PTR>(token_));
  token_ = 0;
  clipboard_raw_.clear();
  iframe_targets_.clear();
  root_target_id_.clear();
  root_frame_id_.clear();
  root_loader_id_.clear();
  root_url_.clear();
  TearDown(false);
}

void PasteAndGoGuard::TearDown(bool close_browser) {
  command_ = 0;
  command_session_ = 0;
  const uint64_t root_page = std::exchange(root_page_session_, 0);
  const uint64_t page = std::exchange(page_session_, 0);
  if (page && framework_) {
    framework_->CloseDevToolsSession(page);
  }
  if (root_page && root_page != page && framework_) {
    framework_->CloseDevToolsSession(root_page);
  }
  if (browser_session_ &&
      std::any_of(messages_.begin(), messages_.end(),
                  [this](const Message& message) {
                    return message.closed &&
                           message.session == browser_session_;
                  })) {
    close_browser = true;
  }
  if (browser_session_ && framework_) {
    if (!close_browser) {
      framework_->SetDevToolsSessionScope(browser_session_, nullptr, 0);
    } else {
      const uint64_t browser = std::exchange(browser_session_, 0);
      framework_->CloseDevToolsSession(browser);
    }
  }
  messages_.clear();
}

LRESULT CALLBACK PasteAndGoGuard::MsgWndProc(HWND hwnd,
                                             UINT msg,
                                             WPARAM wparam,
                                             LPARAM lparam) {
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    ::SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                        reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    return TRUE;
  }
  auto* self = reinterpret_cast<PasteAndGoGuard*>(
      ::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (!self) {
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  if (msg == kPump) {
    self->Pump();
    return 0;
  }
  if (msg == WM_TIMER && self->token_ &&
      wparam == static_cast<UINT_PTR>(self->token_)) {
    self->Cancel();
    return 0;
  }
  return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

void PasteAndGoGuard::OnDevToolsMessage(uint64_t session,
                                        const char* json,
                                        size_t length) {
  if (!token_ || !json ||
      (session != browser_session_ && session != page_session_ &&
       session != root_page_session_)) {
    return;
  }
  messages_.push_back({token_, session, std::string(json, length), false});
  ::PostMessageW(msg_hwnd_, kPump, 0, 0);
}

void PasteAndGoGuard::OnDevToolsSessionClosed(uint64_t session) {
  if (session != browser_session_ && session != page_session_ &&
      session != root_page_session_) {
    return;
  }
  messages_.push_back({token_, session, {}, true});
  ::PostMessageW(msg_hwnd_, kPump, 0, 0);
}

void PasteAndGoGuard::Pump() {
  while (!messages_.empty()) {
    Message message = std::move(messages_.front());
    messages_.pop_front();
    if (message.closed && message.session == browser_session_) {
      // phi_framework_api.h requires CloseDevToolsSession even after
      // OnDevToolsSessionClosed.
      const uint64_t closed_browser = std::exchange(browser_session_, 0);
      if (closed_browser && framework_) {
        framework_->CloseDevToolsSession(closed_browser);
      }
      Cancel();
      continue;
    }
    if (token_ && message.token == token_ &&
        (message.session == browser_session_ ||
         message.session == page_session_ ||
         message.session == root_page_session_)) {
      if (message.closed) {
        Cancel();
      } else {
        Handle(message);
      }
    }
  }
}

void PasteAndGoGuard::Send(Step step,
                           const char* method,
                           base::DictValue params) {
  step_ = step;
  if (next_command_ == std::numeric_limits<int>::max()) {
    next_command_ = 0;
  }
  command_ = ++next_command_;
  command_session_ = step == Step::kTargets ? browser_session_ : page_session_;
  base::DictValue message;
  message.Set("id", command_);
  message.Set("method", method);
  message.Set("params", std::move(params));
  std::string json;
  if (!base::JSONWriter::Write(message, &json)) {
    Cancel();
    return;
  }
  framework_->SendDevToolsMessage(command_session_, json.data(), json.size());
}

bool PasteAndGoGuard::SwitchToFrameTarget(const std::string& frame_id) {
  auto it = iframe_targets_.find(frame_id);
  if (it == iframe_targets_.end()) {
    return false;
  }
  if (!root_page_session_) {
    root_page_session_ = std::exchange(page_session_, 0);
  } else {
    const uint64_t previous = std::exchange(page_session_, 0);
    if (previous && previous != root_page_session_) {
      framework_->CloseDevToolsSession(previous);
    }
  }
  page_session_ = framework_->OpenDevToolsSession(it->second.c_str(), this);
  if (!page_session_) {
    return false;
  }
  const int64_t scope = source_browser_.value;
  framework_->SetDevToolsSessionScope(page_session_, &scope, 1);
  CreateWorld(frame_id);
  return true;
}

void PasteAndGoGuard::CreateWorld(const std::string& frame_id) {
  base::DictValue params;
  params.Set("frameId", frame_id);
  params.Set("worldName", "phi-wode-paste-and-go");
  params.Set("grantUniveralAccess", false);
  Send(Step::kWorld, "Page.createIsolatedWorld", std::move(params));
}

void PasteAndGoGuard::EvaluateEditable(int context_id) {
  current_context_id_ = context_id;
  base::DictValue params;
  params.Set("contextId", context_id);
  params.Set("expression", kProbeEditable);
  params.Set("returnByValue", true);
  params.Set("silent", true);
  params.Set("userGesture", false);
  Send(Step::kEval, "Runtime.evaluate", std::move(params));
}

void PasteAndGoGuard::Handle(const Message& message) {
  auto parsed = base::JSONReader::ReadDict(message.json, base::JSON_PARSE_RFC);
  const auto id = parsed ? parsed->FindInt("id") : std::nullopt;
  if (!id || *id != command_ || message.session != command_session_) {
    return;
  }
  command_ = 0;
  if (!TargetStillCurrent()) {
    Cancel();
    return;
  }
  const auto* result = parsed->FindDict("result");
  if (!result || parsed->Find("error") || result->Find("exceptionDetails")) {
    Cancel();
    return;
  }
  switch (step_) {
    case Step::kTargets: {
      const auto* targets = result->FindList("targetInfos");
      std::string target;
      if (targets) {
        for (const auto& entry : *targets) {
          const auto* info = entry.GetIfDict();
          const auto* type = info ? info->FindString("type") : nullptr;
          const auto* target_id = info ? info->FindString("targetId") : nullptr;
          const auto* subtype = info ? info->FindString("subtype") : nullptr;
          if (!type || !target_id) {
            continue;
          }
          if (*type == "iframe") {
            iframe_targets_[*target_id] = *target_id;
            continue;
          }
          if (subtype && !subtype->empty()) {
            continue;
          }
          if (*type == "page" &&
              framework_->TabIdForCdpTarget(target_id->c_str()) ==
                  source_tab_.value) {
            if (!target.empty()) {
              Cancel();
              return;
            }
            target = *target_id;
          }
        }
      }
      if (target.empty()) {
        // Ambiguous or non-page target: decline navigation rather than
        // risking hijacking an unknown surface.
        Cancel();
        return;
      }
      root_target_id_ = target;
      page_session_ = framework_->OpenDevToolsSession(target.c_str(), this);
      if (!page_session_) {
        Cancel();
        return;
      }
      const int64_t scope = source_browser_.value;
      framework_->SetDevToolsSessionScope(page_session_, &scope, 1);
      Send(Step::kTree, "Page.getFrameTree");
      return;
    }
    case Step::kTree: {
      if (!ReadRootFrameInfo(*result, &root_frame_id_, &root_loader_id_,
                             &root_url_) ||
          root_loader_id_.empty()) {
        Cancel();
        return;
      }
      CreateWorld(root_frame_id_);
      return;
    }
    case Step::kWorld: {
      const auto context = result->FindInt("executionContextId");
      if (!context || *context <= 0) {
        Cancel();
        return;
      }
      EvaluateEditable(*context);
      return;
    }
    case Step::kEval: {
      const auto* remote = result->FindDict("result");
      const auto* val = remote ? remote->FindDict("value") : nullptr;
      const std::string* state = val ? val->FindString("state") : nullptr;
      if (!state) {
        Cancel();
        return;
      }
      if (*state == "editable") {
        // Blink already handled (or a custom paste listener handled) the paste;
        // do NOT insert synthetic text a second time.
        Cancel();
        return;
      }
      if (*state == "iframe") {
        if (frame_depth_ >= kMaxFrameDepth) {
          Cancel();
          return;
        }
        ++frame_depth_;
        base::DictValue params;
        params.Set("contextId", current_context_id_);
        params.Set("expression", kResolveActiveFrame);
        params.Set("returnByValue", false);
        params.Set("silent", true);
        params.Set("userGesture", false);
        Send(Step::kFrameObj, "Runtime.evaluate", std::move(params));
        return;
      }
      if (*state == "none") {
        ConfirmRootDocument();
        return;
      }
      Cancel();
      return;
    }
    case Step::kFrameObj: {
      const auto* remote = result->FindDict("result");
      const std::string* object_id =
          remote ? remote->FindString("objectId") : nullptr;
      if (!object_id || object_id->empty()) {
        Cancel();
        return;
      }
      base::DictValue params;
      params.Set("objectId", *object_id);
      params.Set("depth", 0);
      Send(Step::kFrameDesc, "DOM.describeNode", std::move(params));
      return;
    }
    case Step::kFrameDesc: {
      const auto* node = result->FindDict("node");
      const std::string* child_frame_id =
          node ? node->FindString("frameId") : nullptr;
      if (!child_frame_id || child_frame_id->empty()) {
        const auto* content_doc =
            node ? node->FindDict("contentDocument") : nullptr;
        child_frame_id =
            content_doc ? content_doc->FindString("frameId") : nullptr;
      }
      if (!child_frame_id || child_frame_id->empty()) {
        Cancel();
        return;
      }
      if (iframe_targets_.contains(*child_frame_id)) {
        if (!SwitchToFrameTarget(*child_frame_id)) {
          Cancel();
        }
        return;
      }
      CreateWorld(*child_frame_id);
      return;
    }
    case Step::kConfirmTree: {
      std::string frame_id, loader_id, url;
      if (!ReadRootFrameInfo(*result, &frame_id, &loader_id, &url) ||
          frame_id != root_frame_id_ || loader_id != root_loader_id_ ||
          url != root_url_) {
        Cancel();
        return;
      }
      FinishPasteAndGo();
      return;
    }
  }
}

}  // namespace phi_client::wode
