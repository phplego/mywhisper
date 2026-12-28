#pragma once
#include "app_state.h"
bool input_helper_init();
bool input_helper_paste_busy();
void input_helper_update(AppState* app);
gboolean input_helper_poll(gpointer data);
void input_helper_copy_and_paste(const std::string& text);
void input_helper_shutdown();
