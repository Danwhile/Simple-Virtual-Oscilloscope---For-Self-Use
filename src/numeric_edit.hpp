#pragma once

#include <windows.h>
#include <cstddef>

namespace scope {

struct WindowPalette;

struct NumericEditOptions {
    double step = 1.0;
    double relativeStep = 0.0;
    double fallback = 0.0;
    int precision = 6;
    double dragStep = 0.0;
    // Optional ordered scale values with static storage duration.
    const double* dragScale = nullptr;
    std::size_t dragScaleSize = 0;
};

// The owner handles range validation in its existing commit message.
bool InstallNumericEdit(HWND edit, UINT commitMessage, NumericEditOptions options = {});
void SetNumericEditPalette(HWND edit, const WindowPalette& palette);

// Call before ordinary dispatch to support wheel adjustment on an unfocused edit.
bool RouteNumericEditWheel(HWND owner, WPARAM wheel, LPARAM screenPoint);

// Finish a captured scrub even when keyboard focus is still in another field.
bool FinishNumericEditDrag(HWND owner);

} // namespace scope
