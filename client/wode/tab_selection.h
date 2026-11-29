#ifndef PHIBROWSER_WIN_CLIENT_WODE_TAB_SELECTION_H_
#define PHIBROWSER_WIN_CLIENT_WODE_TAB_SELECTION_H_

#include <windows.h>

#include <optional>
#include <set>
#include <string>
#include <vector>

#include "client/phi_ids.h"
#include "client/phi_sidebar_model.h"

namespace phi_framework {
class PhiFramework;
struct WindowSnapshot;
}  // namespace phi_framework

namespace phi_client {
struct PhiMenuSpec;
struct PhiPalette;
struct PhiPopupMenuRequest;
struct TabRow;
class PhiShellWindow;
}  // namespace phi_client

namespace phi_client::wode {

struct TabSelectionSnapshot {
  BrowserId browser;
  std::string space_id;
  std::vector<TabId> seed_ids;
  std::vector<TabId> all_ids;

  bool valid() const { return browser.valid() && !all_ids.empty(); }
};

class TabSelection {
 public:
  void Reconcile(BrowserId browser, const std::vector<TabRow>& rows);
  bool Clear();
  bool Contains(const SidebarKey& key) const;
  bool Active() const { return !keys_.empty(); }

  void Toggle(BrowserId browser,
              const std::vector<TabRow>& rows,
              const SidebarKey& clicked);
  void SelectRange(BrowserId browser,
                   const std::vector<TabRow>& rows,
                   const SidebarKey& clicked);

  TabSelectionSnapshot Snapshot(const std::string& space_id,
                                const std::vector<TabRow>& rows) const;

 private:
  void EnsureBrowser(BrowserId browser);
  void Normalize(const std::vector<TabRow>& rows);

  BrowserId browser_;
  std::set<SidebarKey> keys_;
  SidebarKey anchor_;
};

// Workaround for MoveTabsToNewWindowByIds not accepting multiple tabs:
// detaches the first selected row to spawn the window, then moves the
// remaining selections one by one.
class PendingNewWindowMoves {
 public:
  bool Detach(phi_framework::PhiFramework* framework,
              const TabSelectionSnapshot& selection);
  void ForgetBrowser(BrowserId browser);
  void OnWindowSnapshot(phi_framework::PhiFramework* framework,
                        const phi_framework::WindowSnapshot& snapshot);

 private:
  struct PendingMove {
    BrowserId source;
    std::vector<TabId> seed_ids;
    std::vector<TabId> move_ids;
  };

  std::optional<PendingMove> pending_;
};

PhiMenuSpec BuildMultiTabMenu(bool can_move_to_new_window);

bool CopySelectedTabUrls(PhiShellWindow& shell,
                         const TabSelectionSnapshot& selection);
bool CloseSelectedTabs(PhiShellWindow& shell,
                       const TabSelectionSnapshot& selection);
void ShowMultiTabMenu(PhiShellWindow& shell,
                      const PhiPopupMenuRequest& popup);

void PaintSelectedTabOutline(HDC dc,
                             const RECT& pill,
                             bool horizontal_tabs,
                             bool active,
                             int radius,
                             int width,
                             int dash,
                             int gap,
                             const PhiPalette& palette);

}  // namespace phi_client::wode

#endif  // PHIBROWSER_WIN_CLIENT_WODE_TAB_SELECTION_H_
