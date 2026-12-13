#pragma once

#include "esp_err.h"
#include "canvas.h"

class UiEngine;

namespace note4::ui {

// Modular screen rendering contract for decoupling standalone screens from UiEngine.
struct ScreenContext {
    UiEngine& engine;
    Canvas& canvas;
    bool full_refresh = false;
};

class Screen {
public:
    virtual ~Screen() = default;
    virtual esp_err_t Render(ScreenContext& context) = 0;
};

}  // namespace note4::ui
