#include "client/wode/link_target_resolver.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "base/json/json_reader.h"
#include "base/json/json_writer.h"

namespace phi_client::wode {
namespace {
constexpr wchar_t kWindowClass[] = L"PhiWodeLinkTargetResolver";
constexpr UINT kPump = WM_APP + 1;
constexpr char kMetrics[] = R"JS((() => {
  const v = window.visualViewport;
  return {innerWidth: window.innerWidth, innerHeight: window.innerHeight,
          scrollX: window.scrollX, scrollY: window.scrollY,
          devicePixelRatio: window.devicePixelRatio,
          scale: v ? v.scale : 1, offsetLeft: v ? v.offsetLeft : 0,
          offsetTop: v ? v.offsetTop : 0};
})())JS";
constexpr char kAnchor[] = R"JS(function() {
  if (!this.isConnected) return undefined;
  if (this.nodeType === 1 &&
      this.namespaceURI === 'http://www.w3.org/1999/xhtml' &&
      ['iframe', 'frame', 'object', 'embed'].includes(this.localName)) {
    return undefined;
  }
  let node = this;
  while (node) {
    if (node.nodeType === 1) {
      if (node.namespaceURI === 'http://www.w3.org/1999/xhtml' &&
          (node.localName === 'a' || node.localName === 'area') &&
          node.hasAttribute('href')) {
        return node.href;
      }
      if (node.namespaceURI === 'http://www.w3.org/2000/svg' &&
          node.localName === 'a') {
        if (node.hasAttribute('href') ||
            node.hasAttributeNS('http://www.w3.org/1999/xlink', 'href')) {
          return new URL(node.href.animVal, node.baseURI).href;
        }
      }
    }
    node = node.assignedSlot || node.parentNode ||
           (node instanceof ShadowRoot ? node.host : null);
  }
  return null;
})JS";
}

LinkTargetResolver::LinkTargetResolver() = default;

LinkTargetResolver::~LinkTargetResolver() {
  token_ = 0;
  reply_ = {};
  TearDown();
  if (msg_hwnd_)
    ::DestroyWindow(msg_hwnd_);
}

void LinkTargetResolver::Init(phi_framework::PhiFramework* framework) {
  framework_ = framework;
  static const ATOM atom = [] {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &LinkTargetResolver::MsgWndProc;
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

uint64_t LinkTargetResolver::Resolve(
    BrowserId source_browser, TabId source_tab, POINT original_screen,
    RECT captured_bounds, const std::string& source_document_url, Reply reply) {
  if (!framework_ || !msg_hwnd_)
    return 0;
  Cancel(token_);
  completions_.clear();
  TearDown(false);
  if (!browser_session_)
    browser_session_ = framework_->OpenDevToolsSession(nullptr, this);
  if (!browser_session_)
    return 0;
  const int64_t scope = source_browser.value;
  framework_->SetDevToolsSessionScope(browser_session_, &scope, 1);
  do {
    ++next_token_;
  } while (!next_token_);
  token_ = next_token_;
  const uint64_t accepted = token_;
  browser_ = source_browser;
  tab_ = source_tab;
  point_ = original_screen;
  bounds_ = captured_bounds;
  document_url_ = source_document_url;
  reply_ = std::move(reply);
  frames_.clear();
  root_frame_.clear();
  hit_frame_.clear();
  root_context_ = 0;
  backend_node_ = 0;
  result_.reset();
  if (!::SetTimer(msg_hwnd_, static_cast<UINT_PTR>(token_), 1000, nullptr) ||
      !BoundsCurrent() || !::PtInRect(&bounds_, point_)) {
    Finish(std::nullopt);
    return accepted;
  }
  base::DictValue filter_entry;
  filter_entry.Set("type", "page");
  filter_entry.Set("exclude", false);
  base::DictValue exclude;
  exclude.Set("exclude", true);
  base::ListValue filter;
  filter.Append(std::move(filter_entry));
  filter.Append(std::move(exclude));
  base::DictValue params;
  params.Set("filter", std::move(filter));
  Send(Step::kTargets, "Target.getTargets", std::move(params));
  return accepted;
}

void LinkTargetResolver::Cancel(uint64_t token) {
  if (!token)
    return;
  std::erase_if(completions_, [token](const Completion& completion) {
    return completion.token == token;
  });
  if (token == token_) {
    ::KillTimer(msg_hwnd_, static_cast<UINT_PTR>(token_));
    token_ = 0;
    reply_ = {};
    TearDown(false);
  } else if (!token_ && token == next_token_) {
    TearDown(false);
  }
}

LRESULT CALLBACK LinkTargetResolver::MsgWndProc(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_NCCREATE) {
    auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
    ::SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                        reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
  }
  auto* self = reinterpret_cast<LinkTargetResolver*>(
      ::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_NCDESTROY)
    ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
  if (self && msg == kPump) {
    self->Pump();
    return 0;
  }
  if (self && msg == WM_TIMER && self->token_ && wparam == self->token_) {
    self->Finish(std::nullopt);
    return 0;
  }
  return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

void LinkTargetResolver::OnDevToolsMessage(
    uint64_t session, const char* json, size_t length) {
  if (!token_ || !json ||
      (session != browser_session_ && session != page_session_))
    return;
  messages_.push_back({token_, session, std::string(json, length), false});
  ::PostMessageW(msg_hwnd_, kPump, 0, 0);
}

void LinkTargetResolver::OnDevToolsSessionClosed(uint64_t session) {
  if (session != browser_session_ && session != page_session_)
    return;
  messages_.push_back({token_, session, {}, true});
  ::PostMessageW(msg_hwnd_, kPump, 0, 0);
}

void LinkTargetResolver::Pump() {
  while (!messages_.empty()) {
    Message message = std::move(messages_.front());
    messages_.pop_front();
    if (message.closed && message.session == browser_session_) {
      Finish(std::nullopt);
      TearDown();
      continue;
    }
    if (token_ && message.token == token_ &&
        (message.session == browser_session_ ||
         message.session == page_session_)) {
      if (message.closed) {
        Finish(std::nullopt);
      } else
        Handle(message);
    }
  }
  if (!completions_.empty()) {
    Completion completion = std::move(completions_.front());
    completions_.pop_front();
    if (completion.reply)
      completion.reply(completion.token, std::move(completion.result));
  }
}

void LinkTargetResolver::Send(
    Step step, const char* method, base::DictValue params) {
  step_ = step;
  if (next_command_ == std::numeric_limits<int>::max()) {
    Finish(std::nullopt);
    return;
  }
  command_ = ++next_command_;
  command_session_ = step == Step::kTargets ? browser_session_ : page_session_;
  base::DictValue message;
  message.Set("id", command_);
  message.Set("method", method);
  message.Set("params", std::move(params));
  std::string json;
  if (!base::JSONWriter::Write(message, &json)) {
    Finish(std::nullopt);
    return;
  }
  framework_->SendDevToolsMessage(command_session_, json.data(), json.size());
}

bool LinkTargetResolver::BoundsCurrent() const {
  int left = 0, top = 0, right = 0, bottom = 0;
  return framework_->TabContentBoundsById(
             browser_.value, tab_.value, &left, &top, &right, &bottom) &&
         left == bounds_.left && top == bounds_.top &&
         right == bounds_.right && bottom == bounds_.bottom &&
         right > left && bottom > top;
}

bool LinkTargetResolver::ReadTree(
    const base::DictValue& tree, std::map<std::string, Frame>& frames) const {
  const auto* frame = tree.FindDict("frame");
  const auto* id = frame ? frame->FindString("id") : nullptr;
  const auto* loader = frame ? frame->FindString("loaderId") : nullptr;
  const auto* url = frame ? frame->FindString("url") : nullptr;
  if (!id || id->empty() || !url)
    return false;
  std::string document_url = *url;
  if (const auto* fragment = frame->FindString("urlFragment"))
    document_url += *fragment;
  if (!frames.emplace(*id, Frame{loader ? *loader : std::string(),
                                  std::move(document_url)}).second)
    return false;
  if (const auto* children = tree.FindList("childFrames")) {
    for (const auto& child : *children) {
      if (!child.is_dict() || !ReadTree(child.GetDict(), frames))
        return false;
    }
  }
  return true;
}

void LinkTargetResolver::CreateWorld(const std::string& frame, Step step) {
  base::DictValue params;
  params.Set("frameId", frame);
  params.Set("worldName", "phi-wode-link-target");
  params.Set("grantUniveralAccess", false);
  Send(step, "Page.createIsolatedWorld", std::move(params));
}

void LinkTargetResolver::ResolveNode(int context) {
  base::DictValue params;
  params.Set("backendNodeId", backend_node_);
  params.Set("executionContextId", context);
  Send(Step::kNode, "DOM.resolveNode", std::move(params));
}

void LinkTargetResolver::Handle(const Message& message) {
  auto parsed = base::JSONReader::ReadDict(message.json, base::JSON_PARSE_RFC);
  const auto id = parsed ? parsed->FindInt("id") : std::nullopt;
  if (!id || *id != command_ || message.session != command_session_)
    return;
  command_ = 0;
  const auto* result = parsed->FindDict("result");
  if (!result || parsed->Find("error") || result->Find("exceptionDetails")) {
    Finish(std::nullopt);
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
          if (subtype && !subtype->empty())
            continue;
          if (type && *type == "page" && target_id &&
              framework_->TabIdForCdpTarget(target_id->c_str()) == tab_.value) {
            if (!target.empty()) {
              Finish(std::nullopt);
              return;
            }
            target = *target_id;
          }
        }
      }
      if (target.empty()) {
        Finish(std::nullopt);
        return;
      }
      page_session_ = framework_->OpenDevToolsSession(target.c_str(), this);
      if (!page_session_) {
        Finish(std::nullopt);
        return;
      }
      const int64_t scope = browser_.value;
      framework_->SetDevToolsSessionScope(page_session_, &scope, 1);
      Send(Step::kTree, "Page.getFrameTree");
      return;
    }
    case Step::kTree: {
      const auto* tree = result->FindDict("frameTree");
      const auto* frame = tree ? tree->FindDict("frame") : nullptr;
      const auto* root = frame ? frame->FindString("id") : nullptr;
      if (!tree || !root || !ReadTree(*tree, frames_) ||
          frames_.at(*root).loader.empty() ||
          frames_.at(*root).url != document_url_) {
        Finish(std::nullopt);
        return;
      }
      root_frame_ = *root;
      CreateWorld(root_frame_, Step::kRootWorld);
      return;
    }
    case Step::kRootWorld:
    case Step::kHitWorld: {
      const auto context = result->FindInt("executionContextId");
      if (!context || *context <= 0) {
        Finish(std::nullopt);
        return;
      }
      if (step_ == Step::kHitWorld) {
        ResolveNode(*context);
        return;
      }
      root_context_ = *context;
      base::DictValue params;
      params.Set("contextId", root_context_);
      params.Set("expression", kMetrics);
      params.Set("returnByValue", true);
      params.Set("silent", true);
      params.Set("userGesture", false);
      Send(Step::kMetrics, "Runtime.evaluate", std::move(params));
      return;
    }
    case Step::kMetrics: {
      const auto* remote = result->FindDict("result");
      const auto* metrics = remote ? remote->FindDict("value") : nullptr;
      if (!metrics || !BoundsCurrent()) {
        Finish(std::nullopt);
        return;
      }
      auto number = [&](const char* key) {
        return metrics->FindDouble(key).value_or(
            std::numeric_limits<double>::quiet_NaN());
      };
      const double width = number("innerWidth"), height = number("innerHeight");
      const double sx = number("scrollX"), sy = number("scrollY");
      const double dpr = number("devicePixelRatio"), scale = number("scale");
      const double ox = number("offsetLeft"), oy = number("offsetTop");
      if (!std::isfinite(width) || width <= 0 || !std::isfinite(height) ||
          height <= 0 || !std::isfinite(dpr) || dpr <= 0 ||
          !std::isfinite(scale) || scale <= 0 || !std::isfinite(sx) ||
          !std::isfinite(sy) || !std::isfinite(ox) || !std::isfinite(oy)) {
        Finish(std::nullopt);
        return;
      }
      const double physical_width = double(bounds_.right) - bounds_.left;
      const double physical_height = double(bounds_.bottom) - bounds_.top;
      const double tolerance = std::max(1.0, dpr);
      const double local_x = (double(point_.x) - bounds_.left) / (dpr * scale);
      const double local_y = (double(point_.y) - bounds_.top) / (dpr * scale);
      if (!std::isfinite(width * dpr) || !std::isfinite(height * dpr) ||
          !std::isfinite(dpr * scale) || !std::isfinite(width / scale) ||
          !std::isfinite(height / scale) || !std::isfinite(local_x) ||
          !std::isfinite(local_y) || local_x < 0 || local_y < 0 ||
          local_x >= width / scale || local_y >= height / scale ||
          std::abs(physical_width - width * dpr) > tolerance ||
          std::abs(physical_height - height * dpr) > tolerance) {
        Finish(std::nullopt);
        return;
      }
      metrics_ = metrics->Clone();
      const double x = sx + ox + local_x;
      const double y = sy + oy + local_y;
      if (!std::isfinite(x) || !std::isfinite(y) ||
          x < std::numeric_limits<int>::min() ||
          x > std::numeric_limits<int>::max() ||
          y < std::numeric_limits<int>::min() ||
          y > std::numeric_limits<int>::max()) {
        Finish(std::nullopt);
        return;
      }
      base::DictValue params;
      params.Set("x", static_cast<int>(std::floor(x)));
      params.Set("y", static_cast<int>(std::floor(y)));
      params.Set("includeUserAgentShadowDOM", false);
      params.Set("ignorePointerEventsNone", false);
      Send(Step::kHit, "DOM.getNodeForLocation", std::move(params));
      return;
    }
    case Step::kHit: {
      const auto* frame = result->FindString("frameId");
      const auto node = result->FindInt("backendNodeId");
      if (!frame || !frames_.contains(*frame) ||
          frames_.at(*frame).loader.empty() || !node || *node <= 0) {
        Finish(std::nullopt);
        return;
      }
      hit_frame_ = *frame;
      backend_node_ = *node;
      if (hit_frame_ == root_frame_)
        ResolveNode(root_context_);
      else
        CreateWorld(hit_frame_, Step::kHitWorld);
      return;
    }
    case Step::kNode: {
      const auto* object = result->FindDict("object");
      const auto* object_id = object ? object->FindString("objectId") : nullptr;
      if (!object_id || object_id->empty()) {
        Finish(std::nullopt);
        return;
      }
      base::DictValue params;
      params.Set("objectId", *object_id);
      params.Set("functionDeclaration", kAnchor);
      params.Set("returnByValue", true);
      params.Set("silent", true);
      params.Set("userGesture", false);
      Send(Step::kAnchor, "Runtime.callFunctionOn", std::move(params));
      return;
    }
    case Step::kAnchor: {
      const auto* remote = result->FindDict("result");
      const auto* value = remote ? remote->Find("value") : nullptr;
      if (!value || (!value->is_none() && !value->is_string())) {
        Finish(std::nullopt);
        return;
      }
      result_ = std::string();
      if (value->is_string()) {
        const std::string& href = value->GetString();
        if (href.starts_with("http://") || href.starts_with("https://"))
          result_ = href;
      }
      Send(Step::kVerify, "Page.getFrameTree");
      return;
    }
    case Step::kVerify: {
      const auto* tree = result->FindDict("frameTree");
      const auto* frame = tree ? tree->FindDict("frame") : nullptr;
      const auto* root = frame ? frame->FindString("id") : nullptr;
      std::map<std::string, Frame> current;
      if (!tree || !root || *root != root_frame_ ||
          !ReadTree(*tree, current) || !current.contains(hit_frame_) ||
          current.at(root_frame_).url != document_url_ ||
          current.at(root_frame_).loader != frames_.at(root_frame_).loader ||
          current.at(hit_frame_).loader != frames_.at(hit_frame_).loader ||
          current.at(hit_frame_).url != frames_.at(hit_frame_).url) {
        Finish(std::nullopt);
        return;
      }
      base::DictValue params;
      params.Set("contextId", root_context_);
      params.Set("expression", kMetrics);
      params.Set("returnByValue", true);
      params.Set("silent", true);
      params.Set("userGesture", false);
      Send(Step::kVerifyMetrics, "Runtime.evaluate", std::move(params));
      return;
    }
    case Step::kVerifyMetrics: {
      const auto* remote = result->FindDict("result");
      const auto* metrics = remote ? remote->FindDict("value") : nullptr;
      if (!metrics) {
        Finish(std::nullopt);
        return;
      }
      for (const char* key : {"innerWidth", "innerHeight", "scrollX", "scrollY",
                              "devicePixelRatio", "scale", "offsetLeft",
                              "offsetTop"}) {
        if (metrics->FindDouble(key) != metrics_.FindDouble(key)) {
          Finish(std::nullopt);
          return;
        }
      }
      Finish(std::move(result_));
      return;
    }
  }
}

void LinkTargetResolver::Finish(std::optional<std::string> result) {
  if (!token_)
    return;
  if (result && (!BoundsCurrent() || std::any_of(
          messages_.begin(), messages_.end(), [this](const Message& message) {
            return message.closed &&
                   (message.session == browser_session_ ||
                    message.session == page_session_);
          }))) {
    result.reset();
  }
  ::KillTimer(msg_hwnd_, static_cast<UINT_PTR>(token_));
  const uint64_t token = std::exchange(token_, 0);
  Reply reply = std::move(reply_);
  TearDown(false);
  completions_.push_back({token, std::move(reply), std::move(result)});
  ::PostMessageW(msg_hwnd_, kPump, 0, 0);
}

void LinkTargetResolver::TearDown(bool close_browser) {
  command_ = 0;
  command_session_ = 0;
  const uint64_t page = std::exchange(page_session_, 0);
  if (page && framework_)
    framework_->CloseDevToolsSession(page);
  if (browser_session_ && std::any_of(
          messages_.begin(), messages_.end(), [this](const Message& message) {
            return message.closed && message.session == browser_session_;
          })) {
    close_browser = true;
  }
  const uint64_t browser = close_browser
      ? std::exchange(browser_session_, 0) : browser_session_;
  if (framework_) {
    if (browser) {
      framework_->SetDevToolsSessionScope(browser, nullptr, 0);
      if (close_browser)
        framework_->CloseDevToolsSession(browser);
    }
  }
  messages_.clear();
}

}
