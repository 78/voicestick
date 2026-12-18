#pragma once

#include "gesture_tracker.h"

#include <gtk/gtk.h>

#include <memory>

namespace voicestick {

class GestureMenu {
public:
    explicit GestureMenu(GtkApplication* application = nullptr);
    ~GestureMenu();

    void Show(GestureAction action, double pointer, bool pinned);
    void Dismiss(bool confirmed);
    void Hide();
    bool Visible() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace voicestick
