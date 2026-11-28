#ifndef PHIBROWSER_WIN_CLIENT_WODE_TAB_PLACEMENT_H_
#define PHIBROWSER_WIN_CLIENT_WODE_TAB_PLACEMENT_H_

#include <set>

#include "chrome/browser/phinomenon/phi_framework/phi_framework_api.h"
#include "chrome/browser/phinomenon/phi_framework/phi_window_snapshot.h"
#include "client/phi_ids.h"

namespace phi_client::wode {

inline void PlaceNewTabAfterAnchor(
    phi_framework::PhiFramework* framework,
    BrowserId window,
    const phi_framework::WindowSnapshot& snapshot,
    TabId tab,
    TabId anchor,
    const std::set<int>& visible_content_ids) {
  if (!framework || !window.valid() || !tab.valid() || !anchor.valid() ||
      tab == anchor) {
    return;
  }
  const phi_framework::TabSnapshot* arrival = nullptr;
  const phi_framework::TabSnapshot* source = nullptr;
  for (const phi_framework::TabSnapshot& candidate : snapshot.tabs) {
    if (candidate.id == tab) {
      arrival = &candidate;
    } else if (candidate.id == anchor) {
      source = &candidate;
    }
  }
  if (!arrival || !source || !arrival->tag.empty() ||
      !arrival->split_id.empty() ||
      arrival->surface != phi_framework::TabSurface::kContent) {
    return;
  }
  if (source->surface != phi_framework::TabSurface::kContent) {
    if (!source->origin.valid()) {
      return;
    }
    const TabId origin = source->origin;
    source = nullptr;
    for (const phi_framework::TabSnapshot& candidate : snapshot.tabs) {
      if (candidate.id == origin &&
          candidate.surface == phi_framework::TabSurface::kContent) {
        source = &candidate;
        break;
      }
    }
    if (!source || source->id == tab) {
      return;
    }
  }
  if (!source->tag.empty() && !visible_content_ids.count(source->id.value)) {
    if (!arrival->group_id.empty()) {
      return;
    }
    for (const phi_framework::TabSnapshot& candidate : snapshot.tabs) {
      if (candidate.id == tab) {
        return;
      }
      if (candidate.surface == phi_framework::TabSurface::kContent &&
          (candidate.tag.empty() ||
           visible_content_ids.count(candidate.id.value))) {
        framework->PlaceNewTabBefore(window.value, tab.value,
                                     candidate.id.value);
        return;
      }
    }
    return;
  }
  framework->MoveTabAfter(window.value, tab.value, source->id.value,
                          source->group_id.c_str());
}

}  // namespace phi_client::wode

#endif  // PHIBROWSER_WIN_CLIENT_WODE_TAB_PLACEMENT_H_
