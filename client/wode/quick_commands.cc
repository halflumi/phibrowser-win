#include "client/wode/quick_commands.h"

#include <windows.h>
#include <commctrl.h>

#include <algorithm>
#include <cwctype>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/json/json_reader.h"
#include "base/memory/raw_ptr_exclusion.h"
#include "base/strings/utf_string_conversions.h"
#include "base/values.h"
#include "chrome/app/chrome_command_ids.h"
#include "chrome/browser/phinomenon/phi_framework/phi_framework_api.h"
#include "client/phi_app_menu.h"
#include "client/phi_dwrite.h"
#include "client/phi_fluent.h"
#include "client/phi_i18n.h"
#include "client/phi_omnibox_session.h"
#include "client/phi_opaque_edit.h"
#include "client/phi_panel.h"
#include "client/phi_popover.h"
#include "client/phi_shell_window.h"
#include "client/phi_sidebar_model.h"
#include "client/phi_theme.h"
#include "client/phi_window_model.h"

namespace phi_client::wode {

namespace {

constexpr int kPanelWidth = 680;
constexpr int kPanelMaxHeight = 520;
constexpr int kFieldHeight = 42;
constexpr int kRowHeight = 36;
constexpr int kHeaderHeight = 26;
constexpr int kPad = 10;
constexpr size_t kSectionCap = 10;
constexpr UINT kMsgLoadSources = WM_APP + 1;

enum class RowKind {
  kHeader,
  kSearchTyped,
  kOmniboxSearch,
  kCommandPath,
  kCommandId,
  kOpenTab,
  kPinnedTab,
  kBookmark,
  kHistoryMatch,
};

struct CommandItem {
  std::wstring title;
  std::wstring category;
  std::wstring search_lower;
  std::wstring title_lower;
  std::wstring shortcut;
  std::vector<std::string> path;
  UINT cmd_id = 0;
  bool checked = false;
};

struct TabItem {
  enum class Source { kOpen, kPinned };
  Source source = Source::kOpen;
  std::wstring title;
  std::wstring url;
  std::wstring detail;
  std::wstring title_lower;
  std::wstring url_lower;
  int64_t tab_id = 0;
  int64_t window_id = 0;
  std::string space_id;
  std::string guid;
  std::string url_utf8;
  std::vector<unsigned char> favicon_bgra;
  int favicon_w = 0;
  int favicon_h = 0;
};

struct BookmarkItem {
  std::wstring title;
  std::wstring url;
  std::wstring detail;
  std::wstring title_lower;
  std::wstring url_lower;
  std::string space_id;
  std::string guid;
  std::string url_utf8;
  std::vector<unsigned char> favicon_bgra;
  int favicon_w = 0;
  int favicon_h = 0;
};

struct OmniboxMatch {
  int line = 0;
  std::wstring title;
  std::wstring subtitle;
  std::wstring url;
  std::string url_utf8;
  bool search_typed = false;
  bool url_typed = false;
  bool history = false;
};

struct ScoredIdx {
  int score = 0;
  size_t index = 0;
};

struct Row {
  RowKind kind = RowKind::kHeader;
  std::wstring title;
  std::wstring subtitle;
  std::wstring detail;
  wchar_t glyph = 0;
  bool checked = false;

  std::vector<std::string> path;
  UINT cmd_id = 0;
  int omnibox_line = -1;
  int64_t tab_id = 0;
  int64_t window_id = 0;
  std::string space_id;
  std::string guid;
  std::string url_utf8;
  std::wstring typed_query;

  const std::vector<unsigned char>* favicon_bgra = nullptr;
  int favicon_w = 0;
  int favicon_h = 0;
};

std::wstring Lower(std::wstring text) {
  if (!text.empty()) {
    ::CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
  }
  return text;
}

std::vector<std::wstring> Tokenize(const std::wstring& query) {
  std::vector<std::wstring> tokens;
  size_t i = 0;
  while (i < query.size()) {
    while (i < query.size() && std::iswspace(query[i])) {
      ++i;
    }
    size_t start = i;
    while (i < query.size() && !std::iswspace(query[i])) {
      ++i;
    }
    if (i > start) {
      tokens.push_back(Lower(query.substr(start, i - start)));
    }
  }
  return tokens;
}

bool IsWordBoundary(const std::wstring& text, size_t pos) {
  return pos == 0 || !std::iswalnum(text[pos - 1]);
}

int ScoreToken(const std::wstring& token, const std::wstring& target_lower) {
  if (token.empty() || target_lower.empty()) {
    return -1;
  }
  if (target_lower == token) {
    return 1000;
  }
  const size_t sub = target_lower.find(token);
  if (sub != std::wstring::npos) {
    if (sub == 0) {
      return 850 - static_cast<int>(std::min<size_t>(target_lower.size(), 100));
    }
    for (size_t pos = sub; pos != std::wstring::npos;
         pos = target_lower.find(token, pos + 1)) {
      if (IsWordBoundary(target_lower, pos)) {
        return 720 - static_cast<int>(std::min<size_t>(pos, 100));
      }
    }
    return 500 - static_cast<int>(std::min<size_t>(sub, 100));
  }

  if (token.size() < 2) {
    return -1;
  }
  size_t ti = 0;
  int bonus = 0;
  size_t first_match = std::wstring::npos;
  size_t prev_match = std::wstring::npos;
  for (size_t i = 0; i < target_lower.size() && ti < token.size(); ++i) {
    if (target_lower[i] == token[ti]) {
      if (first_match == std::wstring::npos) {
        first_match = i;
      }
      if (IsWordBoundary(target_lower, i)) {
        bonus += 35;
      }
      if (prev_match != std::wstring::npos && i == prev_match + 1) {
        bonus += 25;
      }
      prev_match = i;
      ++ti;
    }
  }
  if (ti < token.size()) {
    return -1;
  }
  const int span = static_cast<int>(prev_match - first_match + 1);
  const int slack = span - static_cast<int>(token.size());
  if (slack > static_cast<int>(token.size()) * 3 && bonus < 35) {
    return -1;
  }
  return std::max(1, 220 + bonus - slack * 8 -
                         static_cast<int>(std::min<size_t>(first_match, 40)));
}

int ScoreItem(const std::vector<std::wstring>& tokens,
              const std::wstring& primary_lower,
              const std::wstring& secondary_lower) {
  int total = 0;
  for (const std::wstring& token : tokens) {
    const int p = ScoreToken(token, primary_lower);
    const int s = secondary_lower.empty()
                      ? -1
                      : ScoreToken(token, secondary_lower);
    const int best = std::max(p >= 0 ? p + 80 : -1, s);
    if (best < 0) {
      return -1;
    }
    total += best;
  }
  return total;
}

bool LooksLikeUrlInput(const std::wstring& text) {
  if (text.find(L' ') != std::wstring::npos ||
      text.find(L'\t') != std::wstring::npos) {
    return false;
  }
  if (text.find(L"://") != std::wstring::npos ||
      text.compare(0, 6, L"about:") == 0 ||
      text.compare(0, 4, L"phi:") == 0 ||
      text.compare(0, 7, L"chrome:") == 0 ||
      text.compare(0, 9, L"localhost") == 0) {
    return true;
  }
  const size_t dot = text.find(L'.');
  return dot != std::wstring::npos && dot > 0 && dot + 1 < text.size();
}

std::string CanonicalUrlKey(const std::string& url) {
  std::string out = url;
  while (out.size() > 1 && out.back() == '/') {
    out.pop_back();
  }
  return out;
}

std::wstring TextOfEdit(HWND edit) {
  if (!edit || !::IsWindow(edit)) {
    return std::wstring();
  }
  const int len = ::GetWindowTextLengthW(edit);
  if (len <= 0) {
    return std::wstring();
  }
  std::wstring out(static_cast<size_t>(len) + 1, L'\0');
  const int got = ::GetWindowTextW(edit, out.data(), len + 1);
  out.resize(got > 0 ? static_cast<size_t>(got) : 0);
  return out;
}

class Panel : public PhiPopover {
 public:
  explicit Panel(PhiShellWindow* controller) : controller_(controller) {}

  ~Panel() override {
    StopQuery();
    if (field_brush_) {
      ::DeleteObject(field_brush_);
    }
  }

  bool Open() {
    HWND owner = controller_ ? controller_->shell_hwnd() : nullptr;
    if (!owner) {
      return false;
    }
    query_browser_ = controller_->active_browser_id();

    ClassSpec spec;
    spec.name = L"PhiWodeQuickCommands";
    spec.cursor = IDC_ARROW;

    Options options;
    options.dismiss_on_escape = false;

    const UINT owner_dpi = ::GetDpiForWindow(owner);
    SIZE size = DesiredSizeForDpi(owner, owner_dpi ? owner_dpi : 96);
    RECT owner_rect = {};
    ::GetWindowRect(owner, &owner_rect);
    const LONG x = (owner_rect.left + owner_rect.right) / 2 - size.cx / 2;
    const LONG y = owner_rect.top + (owner_rect.bottom - owner_rect.top) / 6;

    Placement placement;
    placement.anchor = {x, y, x, y};
    placement.side = PhiPopoverSide::kExplicit;
    placement.clamp = true;
    placement.monitor_from_owner = true;

    if (!CreatePopover(spec, owner, size, placement, options)) {
      return false;
    }
    EnableTooltips(false);
    instance = this;

    const RECT edit_rc = FieldEditRect(size.cx);
    field_ = ::CreateWindowExW(
        0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT,
        edit_rc.left, edit_rc.top, edit_rc.right - edit_rc.left,
        edit_rc.bottom - edit_rc.top, hwnd(), nullptr,
        ::GetModuleHandleW(nullptr), nullptr);
    ::SendMessageW(field_, WM_SETFONT, reinterpret_cast<WPARAM>(FieldFont()),
                   FALSE);
    ::SetWindowLongPtrW(field_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    field_base_proc_ = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(
        field_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&FieldProc)));

    Show();
    ::SetFocus(field_);
    ::UpdateWindow(hwnd());
    ::PostMessageW(hwnd(), kMsgLoadSources, 0, 0);
    return true;
  }

  PhiShellWindow* controller() const { return controller_; }

  void Close(bool focus_content) {
    if (!alive() || closing_) {
      return;
    }
    closing_ = true;
    if (instance == this) {
      instance = nullptr;
    }
    PhiShellWindow* controller = controller_;
    StopQuery();
    Dismiss();
    if (focus_content && controller) {
      controller->FocusPageBrowser();
    }
  }

  void HandleOmniboxResults(BrowserId browser_id, const std::string& json) {
    if (closing_ || !query_active_ || browser_id != query_browser_ ||
        !controller_ || controller_->active_browser_id() != query_browser_ ||
        ::GetFocus() != field_) {
      return;
    }
    std::optional<base::DictValue> root =
        base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC);
    if (!root) {
      return;
    }
    std::wstring input;
    if (const std::string* text = root->FindString("input")) {
      input = base::UTF8ToWide(*text);
    }
    const std::wstring current = PhiOmniboxTrimTyped(TextOfEdit(field_));
    if (PhiOmniboxTrimTyped(input) != current || current.empty()) {
      return;
    }

    omnibox_matches_.clear();
    if (const base::ListValue* matches = root->FindList("matches")) {
      for (const base::Value& v : *matches) {
        const base::DictValue* m = v.GetIfDict();
        if (!m) {
          continue;
        }
        const std::string* type_str = m->FindString("type");
        const std::string type = type_str ? *type_str : std::string();
        if (type == "pedal") {
          continue;
        }
        std::wstring url;
        std::string url_utf8;
        if (const std::string* s = m->FindString("url")) {
          url_utf8 = *s;
          url = PhiOmniboxBrandUrl(base::UTF8ToWide(*s));
        }
        if (url_utf8.empty()) {
          continue;
        }
        std::wstring contents;
        if (const std::string* s = m->FindString("contents")) {
          contents = PhiOmniboxBrandUrl(base::UTF8ToWide(*s));
        }
        std::wstring description;
        if (const std::string* s = m->FindString("description")) {
          description = base::UTF8ToWide(*s);
        }
        if (contents.empty() && description.empty()) {
          continue;
        }
        const bool swap = m->FindBool("swap").value_or(false);
        OmniboxMatch match;
        match.line = m->FindInt("line").value_or(0);
        match.title = swap ? description : contents;
        match.subtitle = swap ? contents : description;
        if (match.title.empty()) {
          match.title = match.subtitle;
          match.subtitle.clear();
        }
        match.url = std::move(url);
        match.url_utf8 = std::move(url_utf8);
        match.search_typed = type == "search-what-you-typed";
        match.url_typed = type == "url-what-you-typed";
        match.history = type.find("history") != std::string::npos;
        if (match.search_typed || match.url_typed || match.history) {
          omnibox_matches_.push_back(std::move(match));
        }
      }
    }

    BuildRows(current, true);
    Invalidate();
  }

  void NoteWindowChanged() {
    if (closing_ || !alive() || !controller_) {
      return;
    }
    if (controller_->active_browser_id() != query_browser_) {
      Close(false);
      return;
    }
    if (favicon_missing_) {
      Invalidate();
    }
  }

  static Panel* instance;

 private:
  struct SpaceTarget {
    std::optional<std::string> space_id;
    std::wstring label;
  };

  HFONT FieldFont() { return fonts().Get(15, FW_NORMAL); }
  HFONT RowFont() { return fonts().Get(13, FW_NORMAL); }
  HFONT DimFont() { return fonts().Get(12, FW_NORMAL); }
  HFONT HeaderFont() { return fonts().Get(11, FW_SEMIBOLD); }
  HFONT SmallIconFont() {
    return fonts().Get({13, FW_NORMAL, PhiIconFaceName()});
  }

  static SIZE DesiredSizeForDpi(HWND owner, UINT dpi) {
    const auto scale = [dpi](int dip) {
      return ::MulDiv(dip, static_cast<int>(dpi), 96);
    };
    SIZE size = {scale(kPanelWidth), scale(kPanelMaxHeight)};
    MONITORINFO monitor = {sizeof(monitor)};
    if (::GetMonitorInfoW(::MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST),
                          &monitor)) {
      size.cx =
          std::min<LONG>(size.cx, monitor.rcWork.right - monitor.rcWork.left -
                                      scale(24));
      size.cy =
          std::min<LONG>(size.cy, monitor.rcWork.bottom - monitor.rcWork.top -
                                      scale(24));
    }
    return size;
  }

  SIZE DesiredSize(HWND owner) const {
    const UINT d = ::GetDpiForWindow(hwnd() ? hwnd() : owner);
    return DesiredSizeForDpi(owner, d ? d : 96);
  }

  RECT FieldEditRect(int panel_width) const {
    const int left = Scaled(kPad) * 2;
    const int edit_h = Scaled(22);
    const int box_h = Scaled(kFieldHeight) - Scaled(4);
    const int top = Scaled(kPad) + (box_h - edit_h) / 2;
    return RECT{left, top,
                std::max(left + 10, panel_width - Scaled(kPad) * 2),
                top + edit_h};
  }

  void StopQuery() {
    if (!query_active_) {
      return;
    }
    query_active_ = false;
    if (controller_ && controller_->framework() && query_browser_.valid()) {
      controller_->framework()->StopOmniboxQuery(query_browser_.value);
    }
  }

  bool ClosesPalette(UINT vk) const {
    const bool ctrl = ::GetKeyState(VK_CONTROL) < 0;
    const bool shift = ::GetKeyState(VK_SHIFT) < 0;
    const bool alt = ::GetKeyState(VK_MENU) < 0;
    return controller_ && controller_->prefs_host() &&
           controller_->prefs_host()->MatchRebindableChord(
               vk, ctrl, shift, alt) == kCmdQuickCommands;
  }

  void FetchCommands() {
    commands_.clear();
    if (!controller_ || !controller_->app_menu()) {
      return;
    }
    std::optional<base::Value> parsed = base::JSONReader::Read(
        controller_->app_menu()->ListJson(false), base::JSON_PARSE_RFC);
    std::set<UINT> seen_ids;

    if (parsed && parsed->is_list()) {
      const auto walk = [&](const auto& self, const base::ListValue& list,
                            const std::vector<std::string>& prefix,
                            const std::wstring& category) -> void {
        for (const base::Value& v : list) {
          const base::DictValue* d = v.GetIfDict();
          if (!d || d->FindBool("separator").value_or(false)) {
            continue;
          }
          const std::string* title_utf8 = d->FindString("title");
          if (!title_utf8 || title_utf8->empty()) {
            continue;
          }
          const std::wstring title = base::UTF8ToWide(*title_utf8);
          if (const base::ListValue* sub = d->FindList("items")) {
            std::vector<std::string> next_prefix = prefix;
            next_prefix.push_back(*title_utf8);
            const std::wstring next_cat =
                category.empty() ? title : (category + L" ▸ " + title);
            self(self, *sub, next_prefix, next_cat);
            continue;
          }
          const int id = d->FindInt("id").value_or(0);
          if (id > 0) {
            seen_ids.insert(static_cast<UINT>(id));
          }
          if (id == static_cast<int>(kCmdQuickCommands) ||
              !d->FindBool("enabled").value_or(true)) {
            continue;
          }
          CommandItem item;
          item.title = title;
          item.category = category;
          item.title_lower = Lower(item.title);
          item.search_lower =
              Lower(category.empty() ? item.title : (category + L" " + item.title));
          if (const std::string* sc = d->FindString("shortcut")) {
            item.shortcut = base::UTF8ToWide(*sc);
          }
          item.checked = d->FindBool("checked").value_or(false);
          item.path = prefix;
          item.path.push_back(*title_utf8);
          commands_.push_back(std::move(item));
        }
      };
      walk(walk, parsed->GetList(), {}, std::wstring());
    }

    phi_framework::PhiFramework* fw = controller_->framework();
    const BrowserId browser = controller_->active_browser_id();
    ChromePrefsHost* prefs = controller_->prefs_host();
    const bool agent = controller_->AgentHoldsInput();

    struct ExtraCmd {
      UINT id;
      const char* label_key;
      const wchar_t* category;
      int idc;
      bool needs_browser;
      bool blocked_by_agent;
    };
    const ExtraCmd extras[] = {
        {kCmdCloseTab, "settings.shortcuts.command.closeTab", L"Tab", 0, true,
         true},
        {kCmdCloseTabsBelow, "sidebar.tabContextMenu.closeTabsBelow", L"Tab", 0,
         true, true},
        {kCmdDuplicateTab, "settings.shortcuts.command.duplicateTab", L"Tab",
         IDC_DUPLICATE_TAB, true, true},
        {kCmdMuteSite, "settings.shortcuts.command.muteSite", L"Tab",
         IDC_WINDOW_MUTE_SITE, true, false},
        {kCmdNewTabToRight, "menuBar.newTabToTheRight", L"Tab", 0, true, true},
        {kCmdNextTab, "settings.shortcuts.command.selectNextTab", L"Tab", 0,
         true, false},
        {kCmdPreviousTab, "settings.shortcuts.command.selectPreviousTab",
         L"Tab", 0, true, false},
        {kCmdCopyUrl, "settings.shortcuts.command.copyURL", L"Edit", 0, true,
         false},
        {kCmdReload, "settings.shortcuts.command.reloadPage", L"View", 0, true,
         false},
        {kCmdForceReload, "settings.shortcuts.command.forceReload", L"View", 0,
         true, false},
        {kCmdOpenLocation, "settings.shortcuts.command.focusAddressBar",
         L"File", 0, false, true},
        {kCmdSearchTabs, "settings.shortcuts.command.searchTabs", L"Window", 0,
         false, false},
        {kCmdCloseWindow, "settings.shortcuts.command.closeWindow", L"Window",
         0, false, false},
        {kCmdNextSpace, "settings.shortcuts.command.selectNextSpace", L"Spaces",
         0, false, false},
        {kCmdPreviousSpace, "settings.shortcuts.command.selectPreviousSpace",
         L"Spaces", 0, false, false},
    };

    for (const ExtraCmd& ex : extras) {
      if (seen_ids.count(ex.id) || (ex.blocked_by_agent && agent)) {
        continue;
      }
      if (ex.needs_browser && (!fw || !browser.valid())) {
        continue;
      }
      if (ex.idc != 0 &&
          (!fw || !browser.valid() ||
           !fw->IsChromiumCommandEnabled(browser.value, ex.idc))) {
        continue;
      }
      if (ex.id == kCmdCopyUrl && controller_->active_tab_url().empty()) {
        continue;
      }
      std::wstring label = PhiStr(ex.label_key);
      const size_t tab_pos = label.find(L'\t');
      if (tab_pos != std::wstring::npos) {
        label.erase(tab_pos);
      }
      CommandItem item;
      item.title = std::move(label);
      item.category = ex.category;
      item.title_lower = Lower(item.title);
      item.search_lower = Lower(item.category + L" " + item.title);
      if (prefs) {
        if (std::optional<std::wstring> chord =
                prefs->RebindableChordLabel(ex.id);
            chord && !chord->empty()) {
          item.shortcut = *chord;
        }
      }
      item.cmd_id = ex.id;
      seen_ids.insert(ex.id);
      commands_.push_back(std::move(item));
    }
  }

  std::vector<SpaceTarget> StoredSpaceTargets() const {
    std::vector<SpaceTarget> targets;
    if (!controller_ || controller_->ShowsIncognito()) {
      return targets;
    }
    SpacesHost* spaces_host = controller_->spaces_host();
    const std::string current_space = controller_->active_space();
    std::vector<PhiSpaceView> regular;
    if (spaces_host) {
      for (const PhiSpaceView& sv : spaces_host->Spaces()) {
        if (!sv.incognito) {
          regular.push_back(sv);
        }
      }
    }
    if (regular.empty() && current_space.empty()) {
      targets.push_back({std::nullopt, std::wstring()});
      return targets;
    }
    if (!current_space.empty()) {
      targets.push_back({current_space, std::wstring()});
    }
    for (const PhiSpaceView& sv : regular) {
      if (sv.id != current_space) {
        targets.push_back(
            {sv.id, regular.size() > 1 ? base::UTF8ToWide(sv.name)
                                       : std::wstring()});
      }
    }
    return targets;
  }

  void EnsureBookmarksLoaded() {
    if (bookmarks_loaded_ || !controller_) {
      return;
    }
    bookmarks_loaded_ = true;
    bookmarks_.clear();
    SidebarHost* sidebar = controller_->sidebar_host();
    if (!sidebar) {
      return;
    }
    for (const SpaceTarget& target : StoredSpaceTargets()) {
      const auto walk_bm = [&](const auto& self, const std::string& parent,
                               const std::wstring& folder_path,
                               int depth) -> void {
        if (depth > 12) {
          return;
        }
        std::vector<PhiStoredRowView> rows =
            target.space_id
                ? sidebar->BookmarkRowsForSpace(*target.space_id, parent)
                : sidebar->BookmarkRows(controller_->slot().value, parent);
        for (PhiStoredRowView& view : rows) {
          if (view.folder) {
            const std::wstring fname = base::UTF8ToWide(view.title);
            const std::wstring next_path =
                folder_path.empty() ? fname : (folder_path + L" / " + fname);
            self(self, view.guid, next_path, depth + 1);
            continue;
          }
          if (view.url.empty()) {
            continue;
          }
          BookmarkItem bm;
          bm.title =
              base::UTF8ToWide(!view.title.empty() ? view.title : view.url);
          bm.url = PhiOmniboxBrandUrl(base::UTF8ToWide(view.url));
          bm.detail = folder_path;
          if (target.space_id) {
            bm.space_id = *target.space_id;
          }
          bm.guid = view.guid;
          bm.url_utf8 = view.url;
          bm.favicon_bgra = std::move(view.favicon_bgra);
          bm.favicon_w = view.favicon_width;
          bm.favicon_h = view.favicon_height;
          bm.title_lower = Lower(bm.title);
          bm.url_lower = Lower(bm.url + L" " + folder_path);
          bookmarks_.push_back(std::move(bm));
        }
      };
      walk_bm(walk_bm, std::string(), target.label, 0);
    }
  }

  void EnsureInitialSourcesLoaded() {
    if (sources_loaded_) {
      return;
    }
    sources_loaded_ = true;
    local_scored_query_.reset();
    tabs_.clear();
    bookmarks_.clear();
    bookmarks_loaded_ = false;
    omnibox_matches_.clear();
    FetchCommands();

    if (!controller_) {
      return;
    }
    SidebarHost* sidebar = controller_->sidebar_host();
    phi_framework::PhiFramework* framework = controller_->framework();
    const int64_t browser = controller_->active_browser_id().value;

    if (framework && browser) {
      std::optional<base::DictValue> data = base::JSONReader::ReadDict(
          framework->SearchTabsDataJson(browser), base::JSON_PARSE_RFC);
      if (data) {
        if (const base::ListValue* open_tabs = data->FindList("openTabs")) {
          for (const base::Value& v : *open_tabs) {
            const base::DictValue* d = v.GetIfDict();
            if (!d) {
              continue;
            }
            TabItem item;
            item.source = TabItem::Source::kOpen;
            if (const std::string* s = d->FindString("title")) {
              item.title = base::UTF8ToWide(*s);
            }
            if (const std::string* s = d->FindString("url")) {
              item.url_utf8 = *s;
              item.url = PhiOmniboxBrandUrl(base::UTF8ToWide(*s));
            }
            if (item.title.empty()) {
              item.title = item.url;
            }
            if (const std::string* s = d->FindString("lastActiveText")) {
              item.detail = base::UTF8ToWide(*s);
            }
            item.tab_id =
                static_cast<int64_t>(d->FindDouble("tabId").value_or(0));
            item.window_id =
                static_cast<int64_t>(d->FindDouble("windowId").value_or(0));
            item.title_lower = Lower(item.title);
            item.url_lower = Lower(item.url);
            tabs_.push_back(std::move(item));
          }
        }
      }
    }

    if (sidebar) {
      std::set<std::string> seen_pin_guids;
      for (const SpaceTarget& target : StoredSpaceTargets()) {
        std::vector<PhiStoredRowView> pins =
            target.space_id
                ? sidebar->PinnedRowsForSpace(*target.space_id)
                : sidebar->PinnedRows(controller_->slot().value);
        for (PhiStoredRowView& pin : pins) {
          if (pin.url.empty() || !seen_pin_guids.insert(pin.guid).second) {
            continue;
          }
          TabItem item;
          item.source = TabItem::Source::kPinned;
          item.title =
              base::UTF8ToWide(!pin.title.empty() ? pin.title : pin.url);
          item.url = PhiOmniboxBrandUrl(base::UTF8ToWide(pin.url));
          item.detail = target.label.empty()
                            ? L"Pinned"
                            : (L"Pinned · " + target.label);
          if (target.space_id) {
            item.space_id = *target.space_id;
          }
          item.guid = pin.guid;
          item.url_utf8 = pin.url;
          item.favicon_bgra = std::move(pin.favicon_bgra);
          item.favicon_w = pin.favicon_width;
          item.favicon_h = pin.favicon_height;
          item.title_lower = Lower(item.title);
          item.url_lower = Lower(item.url);
          tabs_.push_back(std::move(item));
        }
      }
    }
  }

  void AppendHeader(const wchar_t* title) {
    Row head;
    head.kind = RowKind::kHeader;
    head.title = title;
    rows_.push_back(std::move(head));
  }

  static Row MakeCommandRow(const CommandItem& cmd) {
    Row r;
    r.kind = cmd.cmd_id ? RowKind::kCommandId : RowKind::kCommandPath;
    r.title = cmd.title;
    r.subtitle = cmd.category;
    r.detail = cmd.shortcut;
    r.glyph = fluent::kCode[0];
    r.checked = cmd.checked;
    r.path = cmd.path;
    r.cmd_id = cmd.cmd_id;
    return r;
  }

  static Row MakeTabRow(const TabItem& tab) {
    Row r;
    r.kind = tab.source == TabItem::Source::kPinned ? RowKind::kPinnedTab
                                                    : RowKind::kOpenTab;
    r.title = tab.title;
    r.subtitle = tab.url;
    r.detail = tab.detail;
    r.glyph = tab.source == TabItem::Source::kPinned ? fluent::kPin[0]
                                                     : fluent::kTabs[0];
    r.tab_id = tab.tab_id;
    r.window_id = tab.window_id;
    r.space_id = tab.space_id;
    r.guid = tab.guid;
    r.url_utf8 = tab.url_utf8;
    if (!tab.favicon_bgra.empty() && tab.favicon_w > 0 && tab.favicon_h > 0) {
      r.favicon_bgra = &tab.favicon_bgra;
      r.favicon_w = tab.favicon_w;
      r.favicon_h = tab.favicon_h;
    }
    return r;
  }

  static Row MakeBookmarkRow(const BookmarkItem& bm) {
    Row r;
    r.kind = RowKind::kBookmark;
    r.title = bm.title;
    r.subtitle = bm.url;
    r.detail = bm.detail;
    r.glyph = fluent::kFavoriteStar[0];
    r.space_id = bm.space_id;
    r.guid = bm.guid;
    r.url_utf8 = bm.url_utf8;
    if (!bm.favicon_bgra.empty() && bm.favicon_w > 0 && bm.favicon_h > 0) {
      r.favicon_bgra = &bm.favicon_bgra;
      r.favicon_w = bm.favicon_w;
      r.favicon_h = bm.favicon_h;
    }
    return r;
  }

  static bool IsDirectSearchRow(RowKind kind) {
    return kind == RowKind::kSearchTyped || kind == RowKind::kOmniboxSearch;
  }

  static bool SameRowIdentity(const Row& a, const Row& b) {
    if (IsDirectSearchRow(a.kind) && IsDirectSearchRow(b.kind)) {
      return a.typed_query == b.typed_query;
    }
    if (a.kind != b.kind) {
      return false;
    }
    switch (a.kind) {
      case RowKind::kHeader:
      case RowKind::kSearchTyped:
      case RowKind::kOmniboxSearch:
        return false;
      case RowKind::kHistoryMatch:
        return !a.url_utf8.empty() && a.url_utf8 == b.url_utf8;
      case RowKind::kCommandPath:
        return a.path == b.path;
      case RowKind::kCommandId:
        return a.cmd_id == b.cmd_id;
      case RowKind::kOpenTab:
        return a.tab_id == b.tab_id && a.window_id == b.window_id;
      case RowKind::kPinnedTab:
      case RowKind::kBookmark:
        return a.guid == b.guid && a.space_id == b.space_id;
    }
    return false;
  }

  void EnsureLocalScored(const std::wstring& trimmed) {
    if (local_scored_query_ && *local_scored_query_ == trimmed) {
      return;
    }
    local_scored_query_ = trimmed;
    local_tokens_ = Tokenize(trimmed);
    cmd_hits_.clear();
    tab_hits_.clear();
    bm_hits_.clear();

    const auto sort_scored = [](std::vector<ScoredIdx>& v) {
      std::stable_sort(v.begin(), v.end(),
                       [](const ScoredIdx& a, const ScoredIdx& b) {
                         return a.score > b.score;
                       });
    };

    for (size_t i = 0; i < commands_.size(); ++i) {
      const int s = ScoreItem(local_tokens_, commands_[i].title_lower,
                              commands_[i].search_lower);
      if (s >= 0) {
        cmd_hits_.push_back({s, i});
      }
    }
    sort_scored(cmd_hits_);

    for (size_t i = 0; i < tabs_.size(); ++i) {
      const int s =
          ScoreItem(local_tokens_, tabs_[i].title_lower, tabs_[i].url_lower);
      if (s >= 0) {
        tab_hits_.push_back({s, i});
      }
    }
    sort_scored(tab_hits_);

    for (size_t i = 0; i < bookmarks_.size(); ++i) {
      const int s = ScoreItem(local_tokens_, bookmarks_[i].title_lower,
                              bookmarks_[i].url_lower);
      if (s >= 0) {
        bm_hits_.push_back({s, i});
      }
    }
    sort_scored(bm_hits_);
  }

  void BuildRows(const std::wstring& raw_query, bool keep_selection = false) {
    std::optional<Row> prior_selected;
    if (keep_selection && user_navigated_ && selected_ >= 0 &&
        selected_ < static_cast<int>(rows_.size()) &&
        rows_[static_cast<size_t>(selected_)].kind != RowKind::kHeader) {
      prior_selected = rows_[static_cast<size_t>(selected_)];
    }

    const std::wstring trimmed = PhiOmniboxTrimTyped(raw_query);
    rows_.clear();
    selected_ = -1;

    if (trimmed.empty()) {
      user_navigated_ = false;
      local_scored_query_.reset();
      if (!commands_.empty()) {
        AppendHeader(L"Commands");
        const size_t count = std::min(commands_.size(), kSectionCap);
        for (size_t i = 0; i < count; ++i) {
          rows_.push_back(MakeCommandRow(commands_[i]));
        }
      }
      if (!tabs_.empty()) {
        AppendHeader(L"Tabs");
        const size_t count = std::min(tabs_.size(), kSectionCap);
        for (size_t i = 0; i < count; ++i) {
          rows_.push_back(MakeTabRow(tabs_[i]));
        }
      }
      for (size_t i = 0; i < rows_.size(); ++i) {
        if (rows_[i].kind != RowKind::kHeader) {
          selected_ = static_cast<int>(i);
          break;
        }
      }
      scroll_ = 0;
      BuildHits();
      return;
    }

    EnsureInitialSourcesLoaded();
    EnsureBookmarksLoaded();
    EnsureLocalScored(trimmed);

    AppendHeader(L"Search");
    const bool url_like = LooksLikeUrlInput(trimmed);
    const OmniboxMatch* direct_match = nullptr;
    for (const OmniboxMatch& m : omnibox_matches_) {
      if (m.url_typed || m.search_typed) {
        direct_match = &m;
        break;
      }
    }
    if (direct_match) {
      Row r;
      r.kind = RowKind::kOmniboxSearch;
      r.title = direct_match->title;
      r.subtitle = direct_match->subtitle;
      r.detail = direct_match->url_typed ? L"Open URL" : L"Web Search";
      r.glyph = direct_match->url_typed ? fluent::kGlobe[0] : fluent::kSearch[0];
      r.omnibox_line = direct_match->line;
      r.url_utf8 = direct_match->url_utf8;
      r.typed_query = trimmed;
      rows_.push_back(std::move(r));
    } else {
      Row r;
      r.kind = RowKind::kSearchTyped;
      r.title = trimmed;
      r.detail = url_like ? L"Open URL in New Tab" : L"Search Web in New Tab";
      r.glyph = url_like ? fluent::kGlobe[0] : fluent::kSearch[0];
      r.typed_query = trimmed;
      rows_.push_back(std::move(r));
    }
    const int first_search_row = 1;

    int first_cmd_row = -1;
    if (!cmd_hits_.empty()) {
      AppendHeader(L"Commands");
      first_cmd_row = static_cast<int>(rows_.size());
      const size_t cap = std::min(cmd_hits_.size(), kSectionCap);
      for (size_t i = 0; i < cap; ++i) {
        rows_.push_back(MakeCommandRow(commands_[cmd_hits_[i].index]));
      }
    }

    int first_tab_row = -1;
    std::set<std::string> shown_urls;
    if (!tab_hits_.empty()) {
      AppendHeader(L"Tabs");
      first_tab_row = static_cast<int>(rows_.size());
      const size_t cap = std::min(tab_hits_.size(), kSectionCap);
      for (size_t i = 0; i < cap; ++i) {
        const TabItem& tab = tabs_[tab_hits_[i].index];
        shown_urls.insert(CanonicalUrlKey(tab.url_utf8));
        rows_.push_back(MakeTabRow(tab));
      }
    }

    int first_bm_row = -1;
    if (!bm_hits_.empty()) {
      AppendHeader(L"Bookmarks");
      first_bm_row = static_cast<int>(rows_.size());
      const size_t cap = std::min(bm_hits_.size(), kSectionCap);
      for (size_t i = 0; i < cap; ++i) {
        const BookmarkItem& bm = bookmarks_[bm_hits_[i].index];
        shown_urls.insert(CanonicalUrlKey(bm.url_utf8));
        rows_.push_back(MakeBookmarkRow(bm));
      }
    }

    std::vector<Row> history_rows;
    int top_hist_score = -1;
    for (const OmniboxMatch& m : omnibox_matches_) {
      if (history_rows.size() >= kSectionCap) {
        break;
      }
      if (!m.history) {
        continue;
      }
      const std::string key = CanonicalUrlKey(m.url_utf8);
      if (!key.empty() && !shown_urls.insert(key).second) {
        continue;
      }
      if (history_rows.empty()) {
        top_hist_score = ScoreItem(local_tokens_, Lower(m.title), Lower(m.url));
      }
      Row r;
      r.kind = RowKind::kHistoryMatch;
      r.title = m.title;
      r.subtitle = m.subtitle.empty() ? m.url : m.subtitle;
      r.detail = L"History";
      r.glyph = fluent::kHistory[0];
      r.omnibox_line = m.line;
      r.url_utf8 = m.url_utf8;
      history_rows.push_back(std::move(r));
    }

    int first_hist_row = -1;
    if (!history_rows.empty()) {
      AppendHeader(L"History");
      first_hist_row = static_cast<int>(rows_.size());
      for (Row& hr : history_rows) {
        rows_.push_back(std::move(hr));
      }
    }

    if (prior_selected) {
      for (size_t i = 0; i < rows_.size(); ++i) {
        if (SameRowIdentity(rows_[i], *prior_selected)) {
          selected_ = static_cast<int>(i);
          break;
        }
      }
    }

    if (selected_ < 0) {
      int best_row = first_search_row;
      int best_score = url_like ? 920 : 620;
      const auto consider = [&](int row_idx, const std::vector<ScoredIdx>& hits,
                                int bonus) {
        if (row_idx >= 0 && !hits.empty() && hits[0].score + bonus > best_score) {
          best_score = hits[0].score + bonus;
          best_row = row_idx;
        }
      };
      consider(first_cmd_row, cmd_hits_, 90);
      consider(first_tab_row, tab_hits_, 60);
      consider(first_bm_row, bm_hits_, 20);
      if (first_hist_row >= 0 && top_hist_score > best_score) {
        best_score = top_hist_score;
        best_row = first_hist_row;
      }
      selected_ = best_row;
    }

    scroll_ = keep_selection ? std::clamp(scroll_, 0, MaxScroll()) : 0;
    if (selected_ >= 0) {
      EnsureVisible(static_cast<size_t>(selected_));
    }
    BuildHits();
  }

  void BuildHits() {
    ClearHits();
    if (!alive()) {
      return;
    }
    const RECT list = ListRect();
    int y = list.top - scroll_;
    for (size_t i = 0; i < rows_.size(); ++i) {
      const int height = rows_[i].kind == RowKind::kHeader
                             ? Scaled(kHeaderHeight)
                             : Scaled(kRowHeight);
      if (rows_[i].kind != RowKind::kHeader) {
        RECT bounds = {list.left, std::max<LONG>(y, list.top), list.right,
                       std::min<LONG>(y + height, list.bottom)};
        if (bounds.bottom > bounds.top) {
          AddHit(bounds, static_cast<int>(i), rows_[i].title,
                 PhiHitRole::kListItem, static_cast<int>(i) == selected_);
        }
      }
      y += height;
    }
  }

  void Requery() {
    user_navigated_ = false;
    const std::wstring trimmed = PhiOmniboxTrimTyped(TextOfEdit(field_));
    omnibox_matches_.clear();
    if (trimmed.empty()) {
      StopQuery();
    } else if (controller_ && controller_->framework() &&
               query_browser_.valid() &&
               controller_->active_browser_id() == query_browser_) {
      query_active_ = true;
      controller_->framework()->StartOmniboxQuery(
          query_browser_.value, base::WideToUTF8(trimmed).c_str(), true);
    }
    BuildRows(trimmed);
    Invalidate();
  }

  RECT ListRect() const {
    RECT rc = {};
    ::GetClientRect(hwnd(), &rc);
    rc.top += Scaled(kPad) + Scaled(kFieldHeight);
    rc.left += Scaled(kPad);
    rc.right -= Scaled(kPad);
    rc.bottom -= Scaled(kPad);
    return rc;
  }

  int MaxScroll() const {
    const RECT list = ListRect();
    return std::max(0, RowTop(rows_.size()) -
                           static_cast<int>(list.bottom - list.top));
  }

  int RowTop(size_t index) const {
    int y = 0;
    for (size_t i = 0; i < index; ++i) {
      y += rows_[i].kind == RowKind::kHeader ? Scaled(kHeaderHeight)
                                             : Scaled(kRowHeight);
    }
    return y;
  }

  void EnsureVisible(size_t index) {
    const RECT list = ListRect();
    const int view = list.bottom - list.top;
    if (view <= 0) {
      return;
    }
    const int top = RowTop(index);
    const int bottom = top + Scaled(kRowHeight);
    if (top - scroll_ < 0) {
      scroll_ = top;
    } else if (bottom - scroll_ > view) {
      scroll_ = bottom - view;
    }
  }

  void MoveSelection(int direction) {
    if (!sources_loaded_) {
      EnsureInitialSourcesLoaded();
      BuildRows(TextOfEdit(field_));
    }
    if (rows_.empty()) {
      return;
    }
    int i = selected_;
    const int count = static_cast<int>(rows_.size());
    for (int step = 0; step < count; ++step) {
      i += direction;
      if (i < 0) {
        i = count - 1;
      } else if (i >= count) {
        i = 0;
      }
      if (rows_[static_cast<size_t>(i)].kind != RowKind::kHeader) {
        selected_ = i;
        user_navigated_ = true;
        EnsureVisible(static_cast<size_t>(i));
        BuildHits();
        Invalidate();
        return;
      }
    }
  }

  void MovePage(int pages) {
    if (!sources_loaded_) {
      EnsureInitialSourcesLoaded();
      BuildRows(TextOfEdit(field_));
    }
    const RECT list = ListRect();
    const int step =
        std::max(1, static_cast<int>((list.bottom - list.top) /
                                     std::max(1, Scaled(kRowHeight))) -
                        1);
    const int dir = pages > 0 ? 1 : -1;
    if (rows_.empty()) {
      return;
    }
    int cur = selected_ < 0 ? 0 : selected_;
    int moved = 0;
    while (moved < step) {
      const int next = cur + dir;
      if (next < 0 || next >= static_cast<int>(rows_.size())) {
        break;
      }
      cur = next;
      if (rows_[static_cast<size_t>(cur)].kind != RowKind::kHeader) {
        selected_ = cur;
        ++moved;
      }
    }
    if (selected_ >= 0) {
      user_navigated_ = true;
      EnsureVisible(static_cast<size_t>(selected_));
      BuildHits();
      Invalidate();
    }
  }

  static TabId ActiveTabIn(phi_framework::PhiFramework* framework,
                           BrowserId window) {
    if (!framework || !window.valid()) {
      return TabId();
    }
    if (const phi_framework::WindowSnapshotView* view =
            framework->Snapshot(window)) {
      for (size_t i = 0; i < view->tab_count; ++i) {
        if (view->tabs[i].active) {
          return view->tabs[i].id;
        }
      }
    }
    return TabId();
  }

  static void OpenTypedInNewTab(PhiShellWindow* controller,
                                const std::wstring& typed) {
    if (!controller || typed.empty() || controller->AgentHoldsInput()) {
      return;
    }
    phi_framework::PhiFramework* framework = controller->framework();
    const BrowserId window = controller->active_browser_id();
    if (!framework || !window.valid()) {
      return;
    }
    const TabId before = ActiveTabIn(framework, window);
    const TabId created = framework->OpenTab(window, "");
    if (!created.valid()) {
      return;
    }
    if (before.valid()) {
      controller->PlaceNewTabAfter(window, created, before);
    }
    framework->Navigate(window.value,
                        base::WideToUTF8(PhiOmniboxStripJavascript(typed)).c_str());
    controller->FocusPageBrowser();
  }

  static void OpenUrlInNewTab(PhiShellWindow* controller,
                              const std::string& url_utf8) {
    if (!controller || url_utf8.empty() || controller->AgentHoldsInput()) {
      return;
    }
    phi_framework::PhiFramework* framework = controller->framework();
    const BrowserId window = controller->active_browser_id();
    if (!framework || !window.valid()) {
      return;
    }
    const TabId before = ActiveTabIn(framework, window);
    const TabId created = framework->OpenTab(window, url_utf8.c_str());
    if (created.valid() && before.valid()) {
      controller->PlaceNewTabAfter(window, created, before);
    }
    controller->FocusPageBrowser();
  }

  static bool ActivateExistingPinnedTab(PhiShellWindow* controller,
                                        const std::string& guid) {
    if (!controller || guid.empty()) {
      return false;
    }
    const PhiWindowModel* model = controller->model();
    phi_framework::PhiFramework* framework = controller->framework();
    WindowHost* window_host = controller->window_host();
    if (!model || !framework || !window_host) {
      return false;
    }
    for (int pane = 0; pane < kSidebarMaxPanes; ++pane) {
      for (const auto& [browser, tab] :
           model->TabsWithTag(TagForPane(guid, pane))) {
        if (framework->ActivateSearchTab(tab.value)) {
          window_host->FocusWindowForBrowser(browser.value);
          return true;
        }
      }
    }
    return false;
  }

  void Commit() {
    if (!sources_loaded_) {
      EnsureInitialSourcesLoaded();
      BuildRows(TextOfEdit(field_));
    }
    if (selected_ < 0 || selected_ >= static_cast<int>(rows_.size())) {
      return;
    }
    const Row row = rows_[static_cast<size_t>(selected_)];
    if (row.kind == RowKind::kHeader) {
      return;
    }
    PhiShellWindow* controller = controller_;
    const BrowserId query_browser = query_browser_;
    const bool had_query = query_active_;
    const bool use_omnibox_match =
        had_query &&
        (row.kind == RowKind::kOmniboxSearch ||
         row.kind == RowKind::kHistoryMatch) &&
        row.omnibox_line >= 0 && controller && !controller->AgentHoldsInput() &&
        controller->active_browser_id() == query_browser;
    if (use_omnibox_match) {
      query_active_ = false;
    }

    Close(false);

    if (!controller) {
      return;
    }
    phi_framework::PhiFramework* framework = controller->framework();
    WindowHost* window_host = controller->window_host();
    const BrowserId window = controller->active_browser_id();

    switch (row.kind) {
      case RowKind::kHeader:
        break;
      case RowKind::kSearchTyped:
        OpenTypedInNewTab(controller, row.typed_query);
        break;
      case RowKind::kOmniboxSearch:
      case RowKind::kHistoryMatch:
        if (use_omnibox_match && framework && window.valid()) {
          const TabId before = ActiveTabIn(framework, window);
          const bool opened = framework->OpenOmniboxMatch(
              window.value, row.omnibox_line,
              phi_framework::PhiFramework::OmniboxDisposition::
                  kNewForegroundTab);
          if (opened) {
            const TabId created = ActiveTabIn(framework, window);
            if (before.valid() && created.valid()) {
              controller->PlaceNewTabAfter(window, created, before);
            }
            controller->FocusPageBrowser();
            break;
          }
          framework->StopOmniboxQuery(query_browser.value);
        }
        if (!row.url_utf8.empty()) {
          OpenUrlInNewTab(controller, row.url_utf8);
        } else {
          OpenTypedInNewTab(controller, row.typed_query);
        }
        break;
      case RowKind::kCommandPath:
        if (controller->app_menu()) {
          controller->app_menu()->InvokePath(row.path);
        }
        break;
      case RowKind::kCommandId:
        if (controller->app_menu()) {
          controller->app_menu()->OnCommand(row.cmd_id, true);
        }
        break;
      case RowKind::kOpenTab:
        if (framework && framework->ActivateSearchTab(row.tab_id) &&
            window_host) {
          window_host->FocusWindowForBrowser(row.window_id);
        }
        break;
      case RowKind::kPinnedTab:
        if (ActivateExistingPinnedTab(controller, row.guid)) {
          break;
        }
        if (!row.space_id.empty() &&
            row.space_id != controller->active_space()) {
          controller->OpenStoredRowInSpace(row.space_id, row.guid,
                                           row.url_utf8);
        } else {
          controller->OpenOrFocusPinned(row.guid, row.url_utf8);
        }
        break;
      case RowKind::kBookmark:
        OpenUrlInNewTab(controller, row.url_utf8);
        break;
    }
  }

  void PaintPanel(HDC dc) {
    RECT rc = {};
    ::GetClientRect(hwnd(), &rc);
    const PhiPalette& pal = PhiWindow::palette();
    HBRUSH bg = ::CreateSolidBrush(pal.card);
    ::FillRect(dc, &rc, bg);
    ::DeleteObject(bg);

    HPEN pen = ::CreatePen(PS_SOLID, 1, pal.border);
    HGDIOBJ old_pen = ::SelectObject(dc, pen);
    HGDIOBJ old_brush = ::SelectObject(dc, ::GetStockObject(NULL_BRUSH));
    if (!dwm_rounded()) {
      ::Rectangle(dc, rc.left, rc.top, rc.right, rc.bottom);
    }
    const int divider_y =
        rc.top + Scaled(kPad) + Scaled(kFieldHeight) - Scaled(4);
    ::MoveToEx(dc, rc.left, divider_y, nullptr);
    ::LineTo(dc, rc.right, divider_y);
    ::SelectObject(dc, old_brush);
    ::SelectObject(dc, old_pen);
    ::DeleteObject(pen);

    ::SetBkMode(dc, TRANSPARENT);

    const RECT list = ListRect();
    ::IntersectClipRect(dc, list.left, list.top, list.right, list.bottom);

    phi_framework::PhiFramework* framework =
        controller_ ? controller_->framework() : nullptr;
    const int64_t browser =
        controller_ ? controller_->active_browser_id().value : 0;
    favicon_missing_ = false;

    if (rows_.empty()) {
      if (sources_loaded_) {
        RECT empty_rc = list;
        empty_rc.bottom = std::min<LONG>(empty_rc.bottom, list.top + Scaled(80));
        HGDIOBJ prev = ::SelectObject(dc, RowFont());
        ::SetTextColor(dc, pal.label_tertiary);
        ::DrawTextW(dc, L"No matching results", -1, &empty_rc,
                    DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        ::SelectObject(dc, prev);
      }
      ::SelectClipRgn(dc, nullptr);
      return;
    }

    int y = list.top - scroll_;
    for (size_t i = 0; i < rows_.size(); ++i) {
      const Row& row = rows_[i];
      const int h = row.kind == RowKind::kHeader ? Scaled(kHeaderHeight)
                                                 : Scaled(kRowHeight);
      if (y + h <= list.top) {
        y += h;
        continue;
      }
      if (y >= list.bottom) {
        break;
      }

      if (row.kind == RowKind::kHeader) {
        RECT r = {list.left + Scaled(8), y, list.right - Scaled(8), y + h};
        HGDIOBJ prev = ::SelectObject(dc, HeaderFont());
        ::SetTextColor(dc, pal.label_dim);
        ::DrawTextW(dc, row.title.c_str(), -1, &r,
                    DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX);
        ::SelectObject(dc, prev);
        y += h;
        continue;
      }

      RECT r = {list.left, y, list.right, y + h};
      if (static_cast<int>(i) == selected_) {
        PhiFillRoundRectAA(dc, r, Scaled(6), pal.hover_strong);
      }

      RECT glyph_rc = {r.left + Scaled(6), r.top, r.left + Scaled(30), r.bottom};
      bool drew_favicon = false;
      const int fav_size = Scaled(16);
      const RECT fav_dest = {(glyph_rc.left + glyph_rc.right - fav_size) / 2,
                             (glyph_rc.top + glyph_rc.bottom - fav_size) / 2,
                             (glyph_rc.left + glyph_rc.right - fav_size) / 2 +
                                 fav_size,
                             (glyph_rc.top + glyph_rc.bottom - fav_size) / 2 +
                                 fav_size};
      if (row.favicon_bgra && row.favicon_w > 0 && row.favicon_h > 0) {
        drew_favicon = PhiDrawBgra(dc, fav_dest, row.favicon_bgra->data(),
                                   row.favicon_w, row.favicon_h);
      } else if (framework && browser && !row.url_utf8.empty() &&
                 (row.kind == RowKind::kOpenTab ||
                  row.kind == RowKind::kHistoryMatch)) {
        int fw_w = 0;
        int fw_h = 0;
        const unsigned char* pixels = framework->FaviconForUrlBgra(
            browser, row.url_utf8.c_str(), &fw_w, &fw_h);
        if (pixels && fw_w > 0 && fw_h > 0) {
          drew_favicon = PhiDrawBgra(dc, fav_dest, pixels, fw_w, fw_h);
        } else {
          favicon_missing_ = true;
        }
      }
      if (!drew_favicon && row.glyph != 0) {
        HGDIOBJ prev = ::SelectObject(dc, SmallIconFont());
        ::SetTextColor(dc, row.checked ? pal.accent : pal.label_dim);
        const wchar_t g[2] = {row.checked ? fluent::kCheckMark[0] : row.glyph,
                              L'\0'};
        PhiDrawTextAA(dc, g, 1, &glyph_rc,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        ::SelectObject(dc, prev);
      }

      int right_limit = r.right - Scaled(10);
      if (!row.detail.empty()) {
        HGDIOBJ prev = ::SelectObject(dc, DimFont());
        RECT measure = {0, 0, Scaled(220), h};
        ::DrawTextW(dc, row.detail.c_str(), -1, &measure,
                    DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        const int detail_w =
            std::min<int>(measure.right - measure.left + Scaled(4),
                          (r.right - glyph_rc.right) * 2 / 5);
        RECT detail_rc = {right_limit - detail_w, r.top, right_limit, r.bottom};
        ::SetTextColor(dc, pal.label_tertiary);
        ::DrawTextW(dc, row.detail.c_str(), -1, &detail_rc,
                    DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS |
                        DT_NOPREFIX);
        ::SelectObject(dc, prev);
        right_limit = detail_rc.left - Scaled(10);
      }

      RECT text_rc = {glyph_rc.right + Scaled(6), r.top, right_limit, r.bottom};
      if (text_rc.right > text_rc.left) {
        HGDIOBJ prev = ::SelectObject(dc, RowFont());
        ::SetTextColor(dc, pal.label);
        RECT measure = text_rc;
        ::DrawTextW(dc, row.title.c_str(), -1, &measure,
                    DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        RECT title_rc = text_rc;
        title_rc.right = std::min<LONG>(
            text_rc.right, text_rc.left + (measure.right - measure.left));
        ::DrawTextW(dc, row.title.c_str(), -1, &title_rc,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS |
                        DT_NOPREFIX);
        if (!row.subtitle.empty() && title_rc.right + Scaled(16) < text_rc.right) {
          RECT sub_rc = {title_rc.right + Scaled(8), r.top, text_rc.right,
                         r.bottom};
          ::SetTextColor(dc, pal.label_dim);
          const std::wstring dim = L"— " + row.subtitle;
          ::DrawTextW(dc, dim.c_str(), -1, &sub_rc,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS |
                          DT_NOPREFIX);
        }
        ::SelectObject(dc, prev);
      }

      y += h;
    }

    ::SelectClipRgn(dc, nullptr);
  }

  static LRESULT CALLBACK FieldProc(HWND hwnd,
                                    UINT msg,
                                    WPARAM wparam,
                                    LPARAM lparam) {
    Panel* self =
        reinterpret_cast<Panel*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCDESTROY) {
      ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      return self && self->field_base_proc_
                 ? ::CallWindowProcW(self->field_base_proc_, hwnd, msg, wparam,
                                     lparam)
                 : ::DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    if (msg == WM_PAINT && self && self->field_base_proc_) {
      const PhiPalette& colors = self->palette();
      if (PhiPaintEditOpaque(hwnd, self->field_base_proc_, colors.card,
                             self->field_surface_,
                             L"Type a command, search, URL, tab, or bookmark...",
                             colors.label_tertiary)) {
        return 0;
      }
    }
    switch (msg) {
      case WM_HELP:
        return 1;
      case WM_KEYDOWN:
      case WM_SYSKEYDOWN:
        if (!self) {
          break;
        }
        if (self->ClosesPalette(static_cast<UINT>(wparam))) {
          self->Close(true);
          return 0;
        }
        if (wparam == VK_DOWN || wparam == VK_UP) {
          self->MoveSelection(wparam == VK_DOWN ? 1 : -1);
          return 0;
        }
        if (wparam == VK_NEXT || wparam == VK_PRIOR) {
          self->MovePage(wparam == VK_NEXT ? 1 : -1);
          return 0;
        }
        if (wparam == VK_RETURN) {
          self->Commit();
          return 0;
        }
        if (wparam == VK_ESCAPE) {
          self->Close(true);
          return 0;
        }
        if (wparam == 'N' && ::GetKeyState(VK_CONTROL) < 0 &&
            ::GetKeyState(VK_SHIFT) >= 0 && ::GetKeyState(VK_MENU) >= 0) {
          self->MoveSelection(1);
          return 0;
        }
        if (wparam == 'P' && ::GetKeyState(VK_CONTROL) < 0 &&
            ::GetKeyState(VK_SHIFT) >= 0 && ::GetKeyState(VK_MENU) >= 0) {
          self->MoveSelection(-1);
          return 0;
        }
        break;
      case WM_CHAR:
        if (wparam == VK_RETURN || wparam == VK_ESCAPE || wparam == 0x0A ||
            wparam == 0x0E || wparam == 0x10) {
          return 0;
        }
        break;
    }
    if (!self || !self->field_base_proc_) {
      return ::DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    const LRESULT result =
        ::CallWindowProcW(self->field_base_proc_, hwnd, msg, wparam, lparam);
    if (PhiEditDrawsDirectly(msg, wparam)) {
      ::InvalidateRect(hwnd, nullptr, FALSE);
    }
    return result;
  }

  LRESULT OnMessage(UINT message,
                    WPARAM w,
                    LPARAM l,
                    bool* handled) override {
    switch (message) {
      case kMsgLoadSources:
        *handled = true;
        if (!closing_ && !sources_loaded_) {
          EnsureInitialSourcesLoaded();
          BuildRows(TextOfEdit(field_));
          Invalidate();
        }
        return 0;
      case WM_SETFOCUS:
        if (!closing_ && field_ && ::IsWindow(field_)) {
          *handled = true;
          ::SetFocus(field_);
          return 0;
        }
        break;
      case WM_HELP:
        *handled = true;
        return 1;
      case WM_COMMAND:
        if (reinterpret_cast<HWND>(l) == field_ && HIWORD(w) == EN_CHANGE) {
          *handled = true;
          Requery();
          return 0;
        }
        break;
      case WM_CTLCOLOREDIT: {
        *handled = true;
        const PhiPalette& colors = palette();
        HDC edit_dc = reinterpret_cast<HDC>(w);
        ::SetTextColor(edit_dc, colors.label);
        ::SetBkColor(edit_dc, colors.card);
        if (!field_brush_ || field_brush_color_ != colors.card) {
          if (field_brush_) {
            ::DeleteObject(field_brush_);
          }
          field_brush_ = ::CreateSolidBrush(colors.card);
          field_brush_color_ = colors.card;
        }
        return reinterpret_cast<LRESULT>(field_brush_);
      }
      default:
        break;
    }
    return PhiPopover::OnMessage(message, w, l, handled);
  }

  PhiPalette QueryPalette() const override {
    return !closing_ && controller_
               ? controller_->CurrentPalette()
               : PhiPopover::QueryPalette();
  }

  void Paint(HDC dc, const RECT&) override { PaintPanel(dc); }

  bool OnKey(WPARAM virtual_key) override {
    if (virtual_key == VK_ESCAPE ||
        ClosesPalette(static_cast<UINT>(virtual_key))) {
      Close(true);
      return true;
    }
    if (virtual_key == VK_RETURN) {
      Commit();
      return true;
    }
    return PhiPopover::OnKey(virtual_key);
  }

  void OnHover(int hit, int) override {
    if (hit < 0) {
      return;
    }
    const int row = hits_[static_cast<size_t>(hit)].key;
    if (row != selected_) {
      selected_ = row;
      user_navigated_ = true;
      BuildHits();
      Invalidate();
    }
  }

  void OnMouseDown(int hit, POINT) override {
    if (hit < 0) {
      if (field_ && ::IsWindow(field_)) {
        ::SetFocus(field_);
      }
      return;
    }
    selected_ = hits_[static_cast<size_t>(hit)].key;
    Commit();
  }

  void OnWheel(int delta, POINT) override {
    scroll_ = std::clamp(scroll_ - delta / 2, 0, MaxScroll());
    BuildHits();
    Invalidate();
  }

  void OnDpiChanged(UINT) override {
    HWND owner = controller_ ? controller_->shell_hwnd() : nullptr;
    SIZE size = owner ? DesiredSize(owner)
                      : SIZE{Scaled(kPanelWidth), Scaled(kPanelMaxHeight)};
    ::SetWindowPos(hwnd(), nullptr, 0, 0, size.cx, size.cy,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    if (field_) {
      ::SendMessageW(field_, WM_SETFONT, reinterpret_cast<WPARAM>(FieldFont()),
                     TRUE);
      const RECT edit_rc = FieldEditRect(size.cx);
      ::SetWindowPos(field_, nullptr, edit_rc.left, edit_rc.top,
                     edit_rc.right - edit_rc.left, edit_rc.bottom - edit_rc.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    BuildHits();
  }

  void OnDismiss() override { Close(false); }

  void OnNcDestroy() override {
    StopQuery();
    if (instance == this) {
      instance = nullptr;
    }
  }

  RAW_PTR_EXCLUSION PhiShellWindow* const controller_;
  BrowserId query_browser_;
  bool closing_ = false;
  bool query_active_ = false;
  bool sources_loaded_ = false;
  bool bookmarks_loaded_ = false;
  bool favicon_missing_ = false;
  bool user_navigated_ = false;

  HWND field_ = nullptr;
  WNDPROC field_base_proc_ = nullptr;
  std::unique_ptr<PhiLayerSurface> field_surface_;
  HBRUSH field_brush_ = nullptr;
  COLORREF field_brush_color_ = 0;

  std::vector<CommandItem> commands_;
  std::vector<TabItem> tabs_;
  std::vector<BookmarkItem> bookmarks_;
  std::vector<OmniboxMatch> omnibox_matches_;
  std::optional<std::wstring> local_scored_query_;
  std::vector<std::wstring> local_tokens_;
  std::vector<ScoredIdx> cmd_hits_;
  std::vector<ScoredIdx> tab_hits_;
  std::vector<ScoredIdx> bm_hits_;
  std::vector<Row> rows_;
  int selected_ = -1;
  int scroll_ = 0;
};

Panel* Panel::instance = nullptr;

}  // namespace

void QuickCommands::Toggle(PhiShellWindow* controller) {
  if (Panel::instance) {
    Panel::instance->Close(true);
    return;
  }
  if (!controller || controller->is_agent()) {
    return;
  }
  Panel* panel = new Panel(controller);
  panel->DeleteWhenDestroyed();
  if (!panel->Open()) {
    delete panel;
  }
}

void QuickCommands::CloseIfBoundTo(const PhiShellWindow* controller) {
  if (Panel::instance && Panel::instance->controller() == controller) {
    Panel* panel = Panel::instance;
    Panel::instance = nullptr;
    panel->Destroy();
  }
}

void QuickCommands::OnOmniboxResults(PhiShellWindow* controller,
                                     BrowserId browser_id,
                                     const std::string& json) {
  if (Panel::instance && Panel::instance->controller() == controller) {
    Panel::instance->HandleOmniboxResults(browser_id, json);
  }
}

void QuickCommands::OnWindowChanged(const PhiShellWindow* controller) {
  if (Panel::instance && Panel::instance->controller() == controller) {
    Panel::instance->NoteWindowChanged();
  }
}

}  // namespace phi_client::wode
