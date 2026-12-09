#ifndef SLOWRX_TXDIALOG_H
#define SLOWRX_TXDIALOG_H

#include <gtk/gtk.h>

GtkWidget *sstv_tx_panel_new(GtkBuilder *builder, GtkWindow *parent,
                             GKeyFile *config);
void sstv_tx_panel_set_received(GtkWidget *panel, GdkPixbuf *received,
                                const char *received_call, double snr_db,
                                gboolean snr_valid);
void sstv_tx_panel_prepare_reply(GtkWidget *panel, GdkPixbuf *received,
                                 const char *received_call, double snr_db,
                                 gboolean snr_valid);
void sstv_tx_panel_settings_changed(GtkWidget *panel);

#endif
