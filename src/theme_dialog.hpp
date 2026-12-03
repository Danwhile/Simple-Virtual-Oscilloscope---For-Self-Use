#pragma once

#include "scope_view.hpp"

#include <functional>

namespace scope {

// The callback receives each preview and receives the original theme if the dialog is canceled.
bool showThemeDialog(HWND owner, ScopeTheme& theme, const std::function<void(const ScopeTheme&)>& preview = {});

} // namespace scope
