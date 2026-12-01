#ifndef PHIBROWSER_WIN_CLIENT_WODE_QUICK_COMMANDS_H_
#define PHIBROWSER_WIN_CLIENT_WODE_QUICK_COMMANDS_H_

#include <string>

#include "client/phi_ids.h"

namespace phi_client {
class PhiShellWindow;
}  // namespace phi_client

namespace phi_client::wode {

class QuickCommands {
 public:
  static void Toggle(PhiShellWindow* controller);
  static void CloseIfBoundTo(const PhiShellWindow* controller);
  static void OnOmniboxResults(PhiShellWindow* controller,
                               BrowserId browser_id,
                               const std::string& json);
  static void OnWindowChanged(const PhiShellWindow* controller);
};

}  // namespace phi_client::wode

#endif  // PHIBROWSER_WIN_CLIENT_WODE_QUICK_COMMANDS_H_
