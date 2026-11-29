#include "client/wode/tab_selection.h"

#include <algorithm>
#include <set>
#include <utility>

#include "base/strings/utf_string_conversions.h"
#include "chrome/browser/phinomenon/phi_framework/phi_framework_api.h"
#include "client/phi_app_model.h"
#include "client/phi_downloads_model.h"
#include "client/phi_dwrite.h"
#include "client/phi_i18n.h"
#include "client/phi_shell_menus.h"
#include "client/phi_shell_window.h"
#include "client/phi_sidebar_view.h"
#include "client/phi_theme.h"
#include "client/phi_toast.h"
#include "client/phi_window_model.h"

namespace phi_client::wode {

namespace {

SidebarKey ActiveRowKey(const std::vector<TabRow>& rows) {
  for (const TabRow& row : rows) {
    if (row.active) {
      return row.key;
    }
  }
  return {};
}

bool PullSnapshot(phi_framework::PhiFramework* framework,
                  const PhiWindowModel* model,
                  BrowserId browser,
                  phi_framework::WindowSnapshot* out) {
  if (!browser.valid()) {
    return false;
  }
  if (framework) {
    if (const phi_framework::WindowSnapshotView* view =
            framework->Snapshot(browser)) {
      *out = phi_framework::ToOwnedSnapshot(*view);
      return true;
    }
  }
  if (model) {
    if (const phi_framework::WindowSnapshot* cached = model->Get(browser)) {
      *out = *cached;
      return true;
    }
  }
  return false;
}

bool CoversAllContentTabs(const phi_framework::WindowSnapshot& snapshot,
                          const std::vector<TabId>& ids) {
  std::set<int> set;
  for (const TabId id : ids) {
    set.insert(id.value);
  }
  bool any_content = false;
  for (const phi_framework::TabSnapshot& tab : snapshot.tabs) {
    if (tab.surface != phi_framework::TabSurface::kContent) {
      continue;
    }
    any_content = true;
    if (!set.count(tab.id.value)) {
      return false;
    }
  }
  return any_content;
}

bool SelectionStillCurrent(const PhiShellWindow& shell,
                           const TabSelectionSnapshot& selection) {
  return selection.valid() && !shell.AgentHoldsInput() &&
         shell.active_browser_id() == selection.browser &&
         shell.active_space() == selection.space_id;
}

}  // namespace

void TabSelection::EnsureBrowser(BrowserId browser) {
  if (browser_ != browser) {
    browser_ = browser;
    keys_.clear();
    anchor_ = {};
  }
}

void TabSelection::Normalize(const std::vector<TabRow>& rows) {
  if (keys_.size() == 1 && *keys_.begin() == ActiveRowKey(rows)) {
    keys_.clear();
    anchor_ = {};
  }
}

void TabSelection::Reconcile(BrowserId browser,
                             const std::vector<TabRow>& rows) {
  if (!browser.valid() || browser_ != browser) {
    Clear();
    browser_ = browser;
    return;
  }
  if (keys_.empty() && anchor_.empty()) {
    return;
  }
  std::set<SidebarKey> valid;
  for (const TabRow& row : rows) {
    if (!row.key.empty()) {
      valid.insert(row.key);
    }
  }
  std::erase_if(keys_,
                [&](const SidebarKey& key) { return !valid.count(key); });
  if (!valid.count(anchor_)) {
    anchor_ = keys_.empty() ? SidebarKey() : *keys_.begin();
  }
  Normalize(rows);
}

bool TabSelection::Clear() {
  const bool had_active = !keys_.empty();
  keys_.clear();
  anchor_ = {};
  return had_active;
}

bool TabSelection::Contains(const SidebarKey& key) const {
  return !key.empty() && keys_.count(key) > 0;
}

void TabSelection::Toggle(BrowserId browser,
                          const std::vector<TabRow>& rows,
                          const SidebarKey& clicked) {
  if (!browser.valid() || PhiIndexOfKey(rows, clicked) < 0) {
    return;
  }
  EnsureBrowser(browser);
  if (keys_.empty()) {
    const SidebarKey active = ActiveRowKey(rows);
    if (!active.empty() && active != clicked) {
      keys_.insert(active);
      keys_.insert(clicked);
      anchor_ = clicked;
    } else if (active.empty()) {
      keys_.insert(clicked);
      anchor_ = clicked;
    }
    return;
  }
  if (keys_.count(clicked)) {
    keys_.erase(clicked);
    if (keys_.empty()) {
      anchor_ = {};
      return;
    }
    if (anchor_ == clicked) {
      const SidebarKey active = ActiveRowKey(rows);
      anchor_ = keys_.count(active) ? active : *keys_.begin();
    }
  } else {
    keys_.insert(clicked);
    anchor_ = clicked;
  }
  Normalize(rows);
}

void TabSelection::SelectRange(BrowserId browser,
                               const std::vector<TabRow>& rows,
                               const SidebarKey& clicked) {
  const int target = PhiIndexOfKey(rows, clicked);
  if (!browser.valid() || target < 0) {
    return;
  }
  EnsureBrowser(browser);
  SidebarKey anchor = anchor_;
  if (PhiIndexOfKey(rows, anchor) < 0) {
    anchor = ActiveRowKey(rows);
  }
  const int start = PhiIndexOfKey(rows, anchor);
  if (start < 0) {
    keys_.clear();
    keys_.insert(clicked);
    anchor_ = clicked;
    return;
  }
  anchor_ = anchor;
  keys_.clear();
  const int lo = std::min(start, target);
  const int hi = std::max(start, target);
  for (int i = lo; i <= hi; ++i) {
    if (!rows[static_cast<size_t>(i)].key.empty()) {
      keys_.insert(rows[static_cast<size_t>(i)].key);
    }
  }
  Normalize(rows);
}

TabSelectionSnapshot TabSelection::Snapshot(
    const std::string& space_id,
    const std::vector<TabRow>& rows) const {
  TabSelectionSnapshot out;
  if (!browser_.valid() || keys_.empty()) {
    return out;
  }
  out.browser = browser_;
  out.space_id = space_id;
  size_t selected_rows = 0;
  std::set<int> seen;
  for (const TabRow& row : rows) {
    if (!keys_.count(row.key)) {
      continue;
    }
    std::vector<TabId> row_ids;
    for (const TabId id : row.PaneIds()) {
      if (id.valid() && seen.insert(id.value).second) {
        row_ids.push_back(id);
        out.all_ids.push_back(id);
      }
    }
    if (row_ids.empty()) {
      continue;
    }
    ++selected_rows;
    if (out.seed_ids.empty()) {
      out.seed_ids.push_back(row_ids[0]);
      if (row_ids.size() >= 2) {
        out.seed_ids.push_back(row_ids[1]);
      }
    }
  }
  if (selected_rows == 0) {
    return {};
  }
  return out;
}

bool PendingNewWindowMoves::Detach(phi_framework::PhiFramework* framework,
                                   const TabSelectionSnapshot& selection) {
  if (!framework || !selection.valid() || pending_) {
    return false;
  }
  phi_framework::WindowSnapshot snapshot;
  if (!PullSnapshot(framework, nullptr, selection.browser, &snapshot)) {
    return false;
  }
  std::vector<TabId> live_all;
  for (const TabId id : selection.all_ids) {
    if (PhiFindTabIn(snapshot, id)) {
      live_all.push_back(id);
    }
  }
  if (live_all.empty() || CoversAllContentTabs(snapshot, live_all)) {
    return false;
  }
  std::vector<TabId> seed;
  for (const TabId id : selection.seed_ids) {
    if (PhiFindTabIn(snapshot, id)) {
      seed.push_back(id);
    }
  }
  if (seed.empty()) {
    seed.push_back(live_all.front());
  }
  // Seed tabs must be cleared of bookmark/pin tags before spawning the window
  // (and restored if detach fails), so they become ordinary tabs in the new
  // window instead of binding to its sidebar bookmarks.
  const std::string seed_split = [&]() -> std::string {
    const auto* first = PhiFindTabIn(snapshot, seed.front());
    return first ? first->split_id : std::string();
  }();
  std::vector<std::pair<TabId, std::string>> cleared_tags;
  for (const auto& tab : snapshot.tabs) {
    if (tab.tag.empty()) {
      continue;
    }
    const bool in_seed =
        (!seed_split.empty() && tab.split_id == seed_split) ||
        std::find(seed.begin(), seed.end(), tab.id) != seed.end();
    if (in_seed) {
      cleared_tags.emplace_back(tab.id, tab.tag);
      framework->SetTabTagById(selection.browser.value, tab.id.value, "");
    }
  }
  if (!framework->MoveTabsToNewWindowByIds(
          selection.browser, seed.data(), static_cast<int>(seed.size()))) {
    for (const auto& [id, tag] : cleared_tags) {
      framework->SetTabTagById(selection.browser.value, id.value, tag.c_str());
    }
    return false;
  }
  if (live_all.size() > seed.size()) {
    PendingMove move;
    move.source = selection.browser;
    move.seed_ids = std::move(seed);
    move.move_ids = std::move(live_all);
    pending_ = std::move(move);
  }
  return true;
}

void PendingNewWindowMoves::ForgetBrowser(BrowserId browser) {
  if (pending_ && pending_->source == browser) {
    pending_.reset();
  }
}

void PendingNewWindowMoves::OnWindowSnapshot(
    phi_framework::PhiFramework* framework,
    const phi_framework::WindowSnapshot& snapshot) {
  if (!framework || !pending_ || !snapshot.window.valid() ||
      snapshot.window == pending_->source) {
    return;
  }
  const bool has_seed = std::any_of(
      pending_->seed_ids.begin(), pending_->seed_ids.end(),
      [&](const TabId id) { return PhiFindTabIn(snapshot, id) != nullptr; });
  if (!has_seed) {
    return;
  }
  PendingMove item = std::move(*pending_);
  pending_.reset();
  for (const TabId id : item.move_ids) {
    if (PhiFindTabIn(snapshot, id)) {
      continue;
    }
    if (framework->MoveTabToWindowById(item.source, id, snapshot.window)) {
      framework->SetTabTagById(snapshot.window.value, id.value, "");
    }
  }
}

PhiMenuSpec BuildMultiTabMenu(bool can_move_to_new_window) {
  PhiMenuSpec spec;
  std::vector<PhiMenuItem>& items = spec.items;
  items.push_back(
      PhiMenuItem::Command("tab.copyUrl", PhiStr("contextMenu.copyLink")));
  PhiMenuItem move = PhiMenuItem::Command(
      "tab.moveToNewWindow", PhiStr("contextMenu.moveToNewWindow"));
  move.enabled = can_move_to_new_window;
  items.push_back(std::move(move));
  items.push_back(PhiMenuItem::Separator());
  items.push_back(
      PhiMenuItem::Command("tab.close", PhiStr("contextMenu.close")));
  return spec;
}

bool CopySelectedTabUrls(PhiShellWindow& shell,
                         const TabSelectionSnapshot& selection) {
  if (!selection.valid()) {
    return false;
  }
  phi_framework::WindowSnapshot snapshot;
  if (!PullSnapshot(shell.framework(), shell.model(), selection.browser,
                    &snapshot)) {
    return false;
  }
  std::wstring joined;
  size_t copied = 0;
  for (const TabId id : selection.all_ids) {
    const phi_framework::TabSnapshot* tab = PhiFindTabIn(snapshot, id);
    if (!tab || tab->url.empty()) {
      continue;
    }
    if (!joined.empty()) {
      joined += L'\n';
    }
    joined += base::UTF8ToWide(tab->url);
    ++copied;
  }
  if (copied == 0) {
    return false;
  }
  PhiCopyTextToClipboard(shell.shell_hwnd(), joined);
  PhiShowToast(shell.shell_hwnd(), shell.CurrentPalette(),
               copied == 1 ? PhiStr("app.copyTabURLsToast.single")
                           : std::to_wstring(copied) + L" " +
                                 PhiStr("app.copyTabURLsToast.single"));
  return true;
}

bool CloseSelectedTabs(PhiShellWindow& shell,
                       const TabSelectionSnapshot& selection) {
  phi_framework::PhiFramework* framework = shell.framework();
  if (!framework || !SelectionStillCurrent(shell, selection)) {
    return false;
  }
  phi_framework::WindowSnapshot snapshot;
  if (!PullSnapshot(framework, shell.model(), selection.browser, &snapshot)) {
    return false;
  }
  std::vector<TabId> live_ids;
  for (const TabId id : selection.all_ids) {
    if (PhiFindTabIn(snapshot, id)) {
      live_ids.push_back(id);
    }
  }
  if (live_ids.empty()) {
    return false;
  }
  if (CoversAllContentTabs(snapshot, live_ids) && !shell.is_incognito() &&
      !shell.is_agent() && model::IsIncognitoSpaceId(selection.space_id)) {
    shell.ClearTabMultiSelection();
    shell.CloseIncognitoSpaceAsking(selection.space_id);
    return true;
  }
  shell.ClearTabMultiSelection();
  for (const TabId id : live_ids) {
    framework->CloseTabById(selection.browser.value, id.value);
  }
  return true;
}

void ShowMultiTabMenu(PhiShellWindow& shell, const PhiPopupMenuRequest& popup) {
  const TabSelectionSnapshot selection = shell.CaptureTabMultiSelection();
  if (!SelectionStillCurrent(shell, selection)) {
    return;
  }
  phi_framework::WindowSnapshot opening_snapshot;
  const bool can_move =
      PullSnapshot(shell.framework(), shell.model(), selection.browser,
                   &opening_snapshot) &&
      !CoversAllContentTabs(opening_snapshot, selection.all_ids);

  const PhiMenuAction action =
      PhiRunPopupMenu(BuildMultiTabMenu(can_move), popup);
  if (!action.valid() || !SelectionStillCurrent(shell, selection)) {
    return;
  }
  if (action.is("tab.copyUrl")) {
    CopySelectedTabUrls(shell, selection);
  } else if (action.is("tab.moveToNewWindow")) {
    if (WindowHost* host = shell.window_host();
        host && host->RequestMoveSelectionToNewWindow(selection)) {
      shell.ClearTabMultiSelection();
    }
  } else if (action.is("tab.close")) {
    CloseSelectedTabs(shell, selection);
  }
}

void PaintSelectedTabOutline(HDC dc,
                             const RECT& pill,
                             bool horizontal_tabs,
                             bool active,
                             int radius,
                             int width,
                             int dash,
                             int gap,
                             const PhiPalette& palette) {
  if (pill.right <= pill.left || pill.bottom <= pill.top) {
    return;
  }
  const COLORREF ink = PhiBlendOver(
      palette.ink, active ? palette.selected : palette.ground_top,
      palette.dark ? 115 : 89);
  if (horizontal_tabs) {
    RECT inset = pill;
    const int d = std::max(1, width);
    inset.left += d;
    inset.top += d;
    inset.right -= d;
    inset.bottom -= d * 2;
    if (inset.right > inset.left && inset.bottom > inset.top) {
      PhiStrokeRoundRectDashedAA(dc, inset, std::max(0, radius - d), ink, width,
                                 dash, gap);
    }
    return;
  }
  PhiStrokeRoundRectDashedAA(dc, pill, radius, ink, width, dash, gap);
}

}  // namespace phi_client::wode
