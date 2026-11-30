/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef AP_UNIXAICOMPLETION_H
#define AP_UNIXAICOMPLETION_H

#include <gtk/gtk.h>

class FV_View;
class XAP_Frame;

bool ap_UnixCompleteWord(FV_View *view);
void ap_UnixEnableIdleCompletion(GtkWidget *editor, GtkIMContext *input, XAP_Frame *frame);

#endif
