// The launcher's UPDATES page and the update check (launcher/updates.cpp; SuperWonders Update does the installing).
#pragma once

namespace nx::launcher {

void updates_init(bool config_mode);  // once, when the launcher shows: starts the background check if it's on
void page_updates(float k);           // the page, inside the launcher's page child
bool updates_busy();                  // checking, downloading or installing: the launcher doesn't quit now
void draw_whats_new_dialog(float w, float h, float k);  // shown once after an update completes
bool draw_update_available_banner(float w, float top_y, float margin, float k, bool on_updates_page);

}  // namespace nx::launcher
