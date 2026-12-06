/* ptyxis-application.c
 *
 * Copyright 2023-2026 Christian Hergert <christian@sourceandstack.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "config.h"

#include <glib/gi18n.h>

#include <stdlib.h>
#include <sys/utsname.h>
#include <sys/wait.h>

#include "ptyxis-action-group.h"
#include "ptyxis-application.h"
#include "ptyxis-application-private.h"
#include "ptyxis-build-ident.h"
#include "ptyxis-client.h"
#include "ptyxis-client-private.h"
#include "ptyxis-command-plan-private.h"
#include "ptyxis-dbus-util.h"
#include "ptyxis-memory-private.h"
#include "ptyxis-palette.h"
#include "ptyxis-preferences-window.h"
#include "ptyxis-session.h"
#include "ptyxis-settings.h"
#include "ptyxis-terminal-intent.h"
#include "ptyxis-util.h"
#include "ptyxis-window.h"

struct _PtyxisApplication
{
  AdwApplication        parent_instance;
  GListStore           *profiles;
  PtyxisSettings       *settings;
  PtyxisShortcuts      *shortcuts;
  DexFuture            *ready;
  DexFuture            *portal_work;
  GQueue                requests;
  gboolean              dispatching;
  GHashTable           *portal_changes;
  char                 *system_font_name;
  GDBusProxy           *portal;
  PtyxisClient         *client;
  char                 *agent_path;
  PtyxisSession        *session;
  GFileMonitor         *xdg_terminals_list_monitor;
  PtyxisTerminalIntent *terminal_intent;
  guint                 has_restored_session : 1;
  guint                 overlay_scrollbars : 1;
  guint                 client_is_fallback : 1;

};

static void ptyxis_application_add_actions (PtyxisApplication *self);

typedef struct
{
  PtyxisApplicationRequestFunc callback;
  gpointer                     data;
  GDestroyNotify               destroy;
} LaunchRequest;

static DexFuture *
ptyxis_application_dispatch (gpointer data)
{
  PtyxisApplication *self = data;
  LaunchRequest *request;

  dex_await (dex_ref (self->ready), NULL);

  while ((request = g_queue_pop_head (&self->requests)))
    {
      request->callback (self, request->data);
      if (request->destroy != NULL)
        request->destroy (request->data);
      g_free (request);
    }

  self->dispatching = FALSE;
  g_application_release (G_APPLICATION (self));

  return dex_future_new_true ();
}

void
_ptyxis_application_queue_request (PtyxisApplication            *self,
                                   PtyxisApplicationRequestFunc  callback,
                                   gpointer                      data,
                                   GDestroyNotify                destroy)
{
  LaunchRequest *request;

  g_return_if_fail (PTYXIS_IS_APPLICATION (self));
  g_return_if_fail (callback != NULL);

  request = g_new0 (LaunchRequest, 1);
  request->callback = callback;
  request->data = data;
  request->destroy = destroy;
  g_queue_push_tail (&self->requests, request);

  if (!self->dispatching)
    {
      self->dispatching = TRUE;
      g_application_hold (G_APPLICATION (self));
      dex_future_disown (dex_scheduler_spawn (NULL,
                                              8 * 1024 * 1024,
                                              ptyxis_application_dispatch,
                                              g_object_ref (self),
                                              g_object_unref));
    }
}

G_DEFINE_FINAL_TYPE (PtyxisApplication, ptyxis_application, ADW_TYPE_APPLICATION)

enum {
  PROP_0,
  PROP_CONTAINERS,
  PROP_DEFAULT_PROFILE,
  PROP_OS_NAME,
  PROP_OVERLAY_SCROLLBARS,
  PROP_PROFILES,
  PROP_SYSTEM_FONT_NAME,
  N_PROPS
};

static GParamSpec *properties[N_PROPS];

PtyxisApplication *
ptyxis_application_new (const char        *application_id,
                        GApplicationFlags  flags)
{
  g_return_val_if_fail (application_id != NULL, NULL);

  return g_object_new (PTYXIS_TYPE_APPLICATION,
                       "application-id", application_id,
                       "flags", flags,
                       NULL);
}

void
_ptyxis_application_set_agent_path (PtyxisApplication *self,
                                    const char        *agent_path)
{
  g_return_if_fail (PTYXIS_IS_APPLICATION (self));
  g_return_if_fail (!g_application_get_is_registered (G_APPLICATION (self)));

  g_set_str (&self->agent_path, agent_path);
}

gboolean
_ptyxis_application_should_ignore_osc_title (PtyxisApplication *self,
                                             const char        *title)
{
  g_assert (PTYXIS_IS_APPLICATION (self));

  if (ptyxis_settings_get_ignore_osc_title (self->settings))
    return TRUE;

  return !ptyxis_str_empty0 (title);
}

void
_ptyxis_application_apply_window_state (PtyxisWindow *window,
                                        gboolean      maximize,
                                        gboolean      fullscreen)
{
  g_assert (PTYXIS_IS_WINDOW (window));

  if (fullscreen)
    gtk_window_fullscreen (GTK_WINDOW (window));
  else if (maximize)
    gtk_window_maximize (GTK_WINDOW (window));
}

gboolean
_ptyxis_application_restore_session (PtyxisApplication *self)
{
  g_assert (PTYXIS_IS_APPLICATION (self));

  if (self->has_restored_session)
    return FALSE;

  if (!ptyxis_session_has_state (self->session))
    return FALSE;

  self->has_restored_session = TRUE;

  return ptyxis_session_restore (self->session, self);
}

void
_ptyxis_application_apply_default_size (PtyxisApplication *self,
                                        PtyxisTerminal    *terminal)
{
  guint columns;
  guint rows;

  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (PTYXIS_IS_TERMINAL (terminal));
  g_assert (PTYXIS_IS_SETTINGS (self->settings));

  if (ptyxis_settings_get_restore_window_size (self->settings))
    ptyxis_settings_get_window_size (self->settings, &columns, &rows);
  else
    ptyxis_settings_get_default_size (self->settings, &columns, &rows);

  if (columns == 0 || rows == 0)
    ptyxis_settings_get_default_size (self->settings, &columns, &rows);

  vte_terminal_set_size (VTE_TERMINAL (terminal), columns, rows);
}

static void
ptyxis_application_open_files (GApplication  *app,
                              GFile        **files,
                              int            n_files,
                              const char    *hint)
{
  PtyxisApplication *self = (PtyxisApplication *)app;
  g_autoptr(PtyxisProfile) profile = NULL;
  PtyxisWindow *window = NULL;

  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (PTYXIS_IS_CLIENT (self->client));
  g_assert (files != NULL);

  if (n_files == 0)
    return;

  /* We want to restore the session so the user doesn't lose it. Only in that
   * case do we want to add a tab to an existing window because otherwise we
   * might added it to a window on another workspace we cannot bring-to-front.
   */
  if (_ptyxis_application_restore_session (self))
    {
      for (const GList *windows = gtk_application_get_windows (GTK_APPLICATION (app));
           windows != NULL;
           windows = windows->next)
        {
          if (PTYXIS_IS_WINDOW (windows->data))
            {
              window = windows->data;
              break;
            }
        }
    }

  if (window == NULL)
    window = ptyxis_window_new_empty ();

  profile = ptyxis_application_dup_default_profile (self);

  for (guint i = 0; i < n_files; i++)
    {
      g_autofree char *uri = g_file_get_uri (files[i]);

      PtyxisTerminal *terminal = NULL;
      PtyxisTab *tab = NULL;

      if (g_file_has_uri_scheme (files[i], "sftp"))
        {
          g_autoptr(GStrvBuilder) command_builder = g_strv_builder_new ();
          g_autoptr(GUri) guri = g_uri_parse (uri, G_URI_FLAGS_NONE, NULL);
          g_auto(GStrv) argv = NULL;
          const char *cwd;
          const char *path;
          const char *host;
          const char *user;
          int port;

          /* This roughly tries to do the same thing as GNOME Terminal does
           * which amounts to "ssh -t user@host 'cd "dir" && exec $SHELL -l'"
           * when we see a sftp:// style URI.
           */

          /* Do nothing if we got an invalid URI */
          if (guri == NULL)
            {
              g_debug ("Failed to parse URI %s", uri);
              continue;
            }

          g_strv_builder_add (command_builder, "ssh");
          g_strv_builder_add (command_builder, "-t");

          if (!(host = g_uri_get_host (guri)))
            {
              g_debug ("Failed to extract host from URI %s", uri);
              continue;
            }

          user = g_uri_get_user (guri);

          if (user != NULL && host != NULL)
            {
              g_autofree char *user_at_host = g_strdup_printf ("%s@%s", user, host);

              g_strv_builder_add (command_builder, user_at_host);
            }
          else
            {
              g_strv_builder_add (command_builder, host);
            }

          if ((port = g_uri_get_port (guri)) > 0)
            {
              g_autofree char *portstr = g_strdup_printf ("%u", port);

              g_strv_builder_add (command_builder, "-p");
              g_strv_builder_add (command_builder, portstr);
            }

          if ((path = g_uri_get_path (guri)))
            {
              g_autofree char *quoted_path = g_shell_quote (path);
              g_autofree char *command = g_strdup_printf ("cd %s && exec $SHELL -l", quoted_path);

              g_strv_builder_add (command_builder, command);
            }

          argv = g_strv_builder_end (command_builder);
          cwd = g_get_home_dir ();

          tab = ptyxis_window_add_tab_for_command (window, NULL, (const char * const *)argv, cwd);
          terminal = ptyxis_tab_get_terminal (tab);

          _ptyxis_application_apply_default_size (self, terminal);
        }
      else
        {
          tab = ptyxis_tab_new (profile);
          terminal = ptyxis_tab_get_terminal (tab);

          _ptyxis_application_apply_default_size (self, terminal);
          ptyxis_tab_set_initial_working_directory_uri (tab, uri);
          ptyxis_window_add_tab (window, tab);
        }

      if (i == 0)
        ptyxis_window_set_active_tab (window, tab);
    }

  gtk_window_present (GTK_WINDOW (window));
}

void
_ptyxis_application_activate_window (GApplication *app,
                                     const char   *title,
                                     gboolean      maximize,
                                     gboolean      fullscreen)
{
  PtyxisApplication *self = (PtyxisApplication *)app;

  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (PTYXIS_IS_CLIENT (self->client));

  for (const GList *windows = gtk_application_get_windows (GTK_APPLICATION (app));
       windows != NULL;
       windows = windows->next)
    {
      if (PTYXIS_IS_WINDOW (windows->data))
        {
          gtk_window_present (windows->data);
          return;
        }
    }

  if (!_ptyxis_application_restore_session (self))
    {
      PtyxisWindow *window = ptyxis_window_new ();
      PtyxisTab *tab = ptyxis_window_get_active_tab (window);

      ptyxis_tab_set_title_prefix (tab, title);
      ptyxis_tab_set_ignore_osc_title (tab, _ptyxis_application_should_ignore_osc_title (self, title));

      _ptyxis_application_apply_window_state (window, maximize, fullscreen);

      gtk_window_present (GTK_WINDOW (window));
    }
}

PtyxisWindow *
_ptyxis_application_get_current_window (PtyxisApplication *self)
{
  GtkWindow *active_window;

  g_assert (PTYXIS_IS_APPLICATION (self));

  if ((active_window = gtk_application_get_active_window (GTK_APPLICATION (self))) &&
      PTYXIS_IS_WINDOW (active_window))
    return PTYXIS_WINDOW (active_window);

  for (const GList *iter = gtk_application_get_windows (GTK_APPLICATION (self));
       iter != NULL;
       iter = iter->next)
    {
      if (PTYXIS_IS_WINDOW (iter->data))
        return PTYXIS_WINDOW (iter->data);
    }

  return NULL;
}

static void
ptyxis_application_preferences (GSimpleAction *action,
                                     GVariant      *param,
                                     gpointer       user_data)
{
  PtyxisApplication *self = user_data;
  PtyxisWindow *parent;

  g_assert (PTYXIS_IS_APPLICATION (self));

  parent = _ptyxis_application_get_current_window (self);
  ptyxis_preferences_window_present (GTK_WIDGET (parent),
                                     parent != NULL &&
                                     gtk_widget_get_width (GTK_WIDGET (parent)) <= 400);
}

static void
ptyxis_application_activate_request (PtyxisApplication *self,
                                     gpointer           data)
{
  _ptyxis_application_activate_window (G_APPLICATION (self), NULL, FALSE, FALSE);
}

static void
ptyxis_application_activate (GApplication *app)
{
  _ptyxis_application_queue_request (PTYXIS_APPLICATION (app),
                                     ptyxis_application_activate_request,
                                     NULL,
                                     NULL);
}

static void
ptyxis_application_command_line_request (PtyxisApplication *self,
                                         gpointer           data)
{
  _ptyxis_command_plan_execute (data, self);
}

static int
ptyxis_application_handle_local_options (GApplication *app,
                                         GVariantDict *options)
{
  g_autoptr(PtyxisCommandPlan) plan = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree char *caller_cwd = NULL;
  int status;

  status = G_APPLICATION_CLASS (ptyxis_application_parent_class)->handle_local_options (app, options);

  if (status >= 0)
    return status;

  caller_cwd = g_get_current_dir ();

  if (!(plan = _ptyxis_command_plan_new (options, caller_cwd, &error)))
    {
      g_printerr ("%s\n", error->message);
      return EXIT_FAILURE;
    }

  return -1;
}

static int
ptyxis_application_command_line (GApplication            *app,
                                 GApplicationCommandLine *cmdline)
{
  g_autoptr(GError) error = NULL;
  PtyxisCommandPlan *plan;
  GVariantDict *options;
  const char *caller_cwd;

  g_assert (PTYXIS_IS_APPLICATION (app));
  g_assert (G_IS_APPLICATION_COMMAND_LINE (cmdline));

  options = g_application_command_line_get_options_dict (cmdline);
  caller_cwd = g_application_command_line_get_cwd (cmdline);

  if (!(plan = _ptyxis_command_plan_new (options, caller_cwd, &error)))
    {
      g_application_command_line_printerr (cmdline, "%s\n", error->message);
      return EXIT_FAILURE;
    }

  _ptyxis_application_queue_request (PTYXIS_APPLICATION (app),
                                     ptyxis_application_command_line_request,
                                     plan,
                                     (GDestroyNotify)_ptyxis_command_plan_free);
  return EXIT_SUCCESS;
}

static void
ptyxis_application_open_request (PtyxisApplication *self,
                                 gpointer           data)
{
  GPtrArray *files = data;

  ptyxis_application_open_files (G_APPLICATION (self), (GFile **)files->pdata, files->len, "");
}

static void
ptyxis_application_open (GApplication  *app,
                         GFile        **files,
                         int            n_files,
                         const char    *hint)
{
  GPtrArray *copy = g_ptr_array_new_with_free_func (g_object_unref);

  for (int i = 0; i < n_files; i++)
    g_ptr_array_add (copy, g_object_ref (files[i]));
  _ptyxis_application_queue_request (PTYXIS_APPLICATION (app),
                                     ptyxis_application_open_request,
                                     copy,
                                     (GDestroyNotify)g_ptr_array_unref);
}

static void
on_portal_settings_changed_cb (PtyxisApplication *self,
                               const char        *sender_name,
                               const char        *signal_name,
                               GVariant          *parameters,
                               gpointer           user_data)
{
  g_autoptr(GVariant) value = NULL;
  const char *schema_id;
  const char *key;

  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (sender_name != NULL);
  g_assert (signal_name != NULL);

  if (g_strcmp0 (signal_name, "SettingChanged") != 0)
    return;

  g_variant_get (parameters, "(&s&sv)", &schema_id, &key, &value);
  if (g_str_equal (schema_id, "org.gnome.desktop.interface"))
    g_hash_table_add (self->portal_changes, g_strdup (key));

  if (g_strcmp0 (schema_id, "org.gnome.desktop.interface") == 0)
    {
      if (g_strcmp0 (key, "monospace-font-name") == 0)
        {
          const char *s = g_variant_get_string (value, NULL);

          if (g_set_str (&self->system_font_name, s))
            g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_SYSTEM_FONT_NAME]);
        }
      else if (g_strcmp0 (key, "overlay-scrolling") == 0)
        {
          gboolean b = g_variant_get_boolean (value);

          if (b != self->overlay_scrollbars)
            {
              self->overlay_scrollbars = b;
              g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_OVERLAY_SCROLLBARS]);
            }
        }
    }
}

static void
parse_portal_settings (PtyxisApplication *self,
                       GVariant          *parameters)
{
  GVariantIter *iter = NULL;
  const char *schema_str;
  GVariant *val;

  g_assert (PTYXIS_IS_APPLICATION (self));

  if (parameters == NULL)
    return;

  g_variant_get (parameters, "(a{sa{sv}})", &iter);

  while (g_variant_iter_loop (iter, "{s@a{sv}}", &schema_str, &val))
    {
      GVariantIter *iter2 = g_variant_iter_new (val);
      const char *key;
      GVariant *v;

      while (g_variant_iter_loop (iter2, "{sv}", &key, &v))
        {
          if (!g_hash_table_contains (self->portal_changes, key) &&
              g_strcmp0 (schema_str, "org.gnome.desktop.interface") == 0)
            {
              const char *str;

              if (g_strcmp0 (key, "monospace-font-name") == 0 &&
                  (str = g_variant_get_string (v, NULL)) &&
                  str[0] != 0)
                g_set_str (&self->system_font_name, str);
              else if (g_strcmp0 (key, "overlay-scrolling") == 0)
                self->overlay_scrollbars = g_variant_get_boolean (v);
            }
        }

      g_variant_iter_free (iter2);
    }

  g_variant_iter_free (iter);
}

static void
ptyxis_application_notify_default_profile_uuid_cb (PtyxisApplication *self,
                                                   GParamSpec        *pspec,
                                                   PtyxisSettings    *settings)
{
  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (PTYXIS_IS_SETTINGS (settings));

  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_DEFAULT_PROFILE]);
}

static void
ptyxis_application_notify_profile_uuids_cb (PtyxisApplication *self,
                                            GParamSpec        *pspec,
                                            PtyxisSettings    *settings)
{
  g_auto(GStrv) profile_uuids = NULL;
  g_autoptr(GPtrArray) array = NULL;
  guint n_items;

  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (PTYXIS_IS_SETTINGS (settings));

  profile_uuids = ptyxis_settings_dup_profile_uuids (settings);
  n_items = g_list_model_get_n_items (G_LIST_MODEL (self->profiles));
  array = g_ptr_array_new_with_free_func (g_object_unref);

  for (guint i = 0; profile_uuids[i]; i++)
    g_ptr_array_add (array, ptyxis_profile_new (profile_uuids[i]));

  g_list_store_splice (self->profiles, 0, n_items, array->pdata, array->len);
}

static void
xdg_terminals_list_changed_cb (PtyxisApplication *self,
                               GFile             *file,
                               GFile             *other_file,
                               GFileMonitorEvent  event,
                               GFileMonitor      *monitor)
{
  GAction *action;

  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (G_IS_FILE (file));
  g_assert (G_IS_FILE_MONITOR (monitor));

  if ((action = g_action_map_lookup_action (G_ACTION_MAP (self), "make-default")) &&
      G_IS_SIMPLE_ACTION (action))
    g_simple_action_set_enabled (G_SIMPLE_ACTION (action), !ptyxis_is_default ());
}

static gboolean
ptyxis_application_should_sandbox_agent (PtyxisApplication *self)
{
  g_autoptr(GFile) file = NULL;
  g_autoptr(GBytes) bytes = NULL;
  g_autofree char *os_release = NULL;

  g_assert (PTYXIS_IS_APPLICATION (self));

  /* Nothing to do if we're not sandboxed */
  if (!g_file_test ("/.flatpak-info", G_FILE_TEST_EXISTS))
    return FALSE;

  /* Some systems we know will absolutely not work with the
   * ptyxis-agent spawned on the host because they lack a
   * compatible glibc and/or linker loader.
   *
   * They will simply get degraded features when in Flatpak.
   *
   * Even if the system does not support it, we will discover
   * that at runtime with a 1 second timeout. Adding things
   * here will gain you that extra second.
   */
  file = g_file_new_for_path ("/var/run/host/os-release");
  if ((bytes = dex_await_boxed (dex_file_load_contents_bytes (file), NULL)))
    {
      os_release = g_strndup (g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes));
      if (strstr (os_release, "\"postmarketOS\"") ||
          strstr (os_release, "\"alpine\"") ||
          strstr (os_release, "NixOS"))
        return TRUE;
    }

  return FALSE;
}

static DexFuture *
ptyxis_application_disconnect_fiber (gpointer data)
{
  PtyxisApplication *self = data;

  g_assert (PTYXIS_IS_APPLICATION (self));

  dex_await (ptyxis_session_flush (self->session), NULL);

  g_application_quit (G_APPLICATION (self));
  g_application_release (G_APPLICATION (self));

  return dex_future_new_true ();
}

static void
ptyxis_application_client_closed_cb (PtyxisApplication *self,
                                     PtyxisClient      *client)
{
  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (PTYXIS_IS_CLIENT (client));

  g_application_hold (G_APPLICATION (self));
  dex_future_disown (dex_scheduler_spawn (NULL,
                                          0,
                                          ptyxis_application_disconnect_fiber,
                                          g_object_ref (self),
                                          g_object_unref));
}

static DexFuture *
ptyxis_application_initialize (gpointer data)
{
  PtyxisApplication *self = data;
  g_autoptr(DexFuture) loading = ptyxis_session_load (self->session);
  g_autoptr(DexFuture) palettes = ptyxis_palette_load_user_palettes ();
  g_autoptr(GError) error = NULL;
  gboolean sandbox_agent = ptyxis_application_should_sandbox_agent (self);

  self->client = dex_await_object (_ptyxis_client_new_for_agent (sandbox_agent,
                                                                 self->agent_path),
                                   &error);

  if (self->client == NULL)
    {
      self->client_is_fallback = TRUE;
      g_warning ("Failed to start host agent: %s; trying sandbox", error->message);
      g_clear_error (&error);
      self->client = dex_await_object (_ptyxis_client_new_for_agent (TRUE, self->agent_path), &error);
      if (self->client == NULL)
        g_error ("Failed to spawn ptyxis-agent in sandbox: %s", error->message);
    }

  g_signal_connect_object (self->client,
                           "closed",
                           G_CALLBACK (ptyxis_application_client_closed_cb),
                           self,
                           G_CONNECT_SWAPPED);

  ptyxis_session_take_state (self->session, dex_await_variant (g_steal_pointer (&loading), NULL));

  dex_await (g_steal_pointer (&palettes), NULL);
  g_application_release (G_APPLICATION (self));

  return dex_future_new_true ();
}

static void
ptyxis_application_portal_proxy_ready (gpointer    data,
                                       GDBusProxy *proxy)
{
  PtyxisApplication *self = data;

  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (G_IS_DBUS_PROXY (proxy));

  g_set_object (&self->portal, proxy);

  g_signal_connect_object (self->portal,
                           "g-signal",
                           G_CALLBACK (on_portal_settings_changed_cb),
                           self, 
                           G_CONNECT_SWAPPED);
}

static void
ptyxis_application_portal_settings_ready (gpointer  data,
                                          GVariant *all)
{
  PtyxisApplication *self = data;

  g_assert (PTYXIS_IS_APPLICATION (self));

  parse_portal_settings (self, all);

  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_SYSTEM_FONT_NAME]);
  g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_OVERLAY_SCROLLBARS]);
}

static void
ptyxis_application_startup (GApplication *application)
{
  PtyxisApplication *self = (PtyxisApplication *)application;
  g_autoptr(GFile) xdg_terminals_list = NULL;
  AdwStyleManager *style_manager;

  g_assert (PTYXIS_IS_APPLICATION (self));

  xdg_terminals_list = g_file_new_build_filename (g_get_user_config_dir (),
                                                  "xdg-terminals.list",
                                                  NULL);

  g_application_set_default (application);
  g_application_set_resource_base_path (G_APPLICATION (self), "/org/gnome/Ptyxis");

  self->portal_changes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->profiles = g_list_store_new (PTYXIS_TYPE_PROFILE);
  self->settings = ptyxis_settings_new ();
  self->shortcuts = ptyxis_shortcuts_new (NULL);

  ptyxis_palette_init_user_palettes ();

  self->xdg_terminals_list_monitor = g_file_monitor (xdg_terminals_list, 0, NULL, NULL);

  G_APPLICATION_CLASS (ptyxis_application_parent_class)->startup (application);

  _ptyxis_memory_init ();

  ptyxis_application_add_actions (self);

  if (self->xdg_terminals_list_monitor != NULL)
    {
      g_signal_connect_object (self->xdg_terminals_list_monitor,
                               "changed",
                               G_CALLBACK (xdg_terminals_list_changed_cb),
                               self,
                               G_CONNECT_SWAPPED);
      xdg_terminals_list_changed_cb (self,
                                     xdg_terminals_list,
                                     NULL,
                                     G_FILE_MONITOR_EVENT_CHANGED,
                                     self->xdg_terminals_list_monitor);
    }

  g_signal_connect_object (self->settings,
                           "notify::profile-uuids",
                           G_CALLBACK (ptyxis_application_notify_profile_uuids_cb),
                           self,
                           G_CONNECT_SWAPPED);
  g_signal_connect_object (self->settings,
                           "notify::default-profile-uuid",
                           G_CALLBACK (ptyxis_application_notify_default_profile_uuid_cb),
                           self,
                           G_CONNECT_SWAPPED);

  ptyxis_application_notify_profile_uuids_cb (self, NULL, self->settings);

  style_manager = adw_style_manager_get_default ();

  g_object_bind_property (self->settings, "interface-style",
                          style_manager, "color-scheme",
                          G_BINDING_SYNC_CREATE | G_BINDING_BIDIRECTIONAL);

  g_application_hold (application);

  self->ready = dex_scheduler_spawn (NULL,
                                     0,
                                     ptyxis_application_initialize,
                                     g_object_ref (self),
                                     g_object_unref);

  dex_future_disown (dex_ref (self->ready));

  self->portal_work = ptyxis_dbus_initialize_portal (G_OBJECT (self),
                                                     ptyxis_application_portal_proxy_ready,
                                                     ptyxis_application_portal_settings_ready);
}

static void
ptyxis_application_shutdown (GApplication *application)
{
  _ptyxis_memory_shutdown ();

  G_APPLICATION_CLASS (ptyxis_application_parent_class)->shutdown (application);
}

static void
ptyxis_application_finalize (GObject *object)
{
  PtyxisApplication *self = (PtyxisApplication *)object;

  g_clear_object (&self->session);
  g_clear_object (&self->xdg_terminals_list_monitor);
  g_clear_object (&self->profiles);
  g_clear_object (&self->portal);
  g_clear_object (&self->shortcuts);
  g_clear_object (&self->settings);
  g_clear_object (&self->client);

  g_clear_pointer (&self->agent_path, g_free);

  dex_clear (&self->ready);
  dex_clear (&self->portal_work);

  g_clear_pointer (&self->portal_changes, g_hash_table_unref);
  g_clear_pointer (&self->system_font_name, g_free);

  G_OBJECT_CLASS (ptyxis_application_parent_class)->finalize (object);
}

static gboolean
ptyxis_application_dbus_register (GApplication     *app,
                                  GDBusConnection  *connection,
                                  const char       *path,
                                  GError          **error)
{
  PtyxisApplication *self = (PtyxisApplication *)app;

  g_assert (PTYXIS_IS_APPLICATION (self));

  if (!G_APPLICATION_CLASS (ptyxis_application_parent_class)->dbus_register (app, connection, path, error))
    return FALSE;

  self->terminal_intent = ptyxis_terminal_intent_new ();

  if (!g_dbus_interface_skeleton_export (G_DBUS_INTERFACE_SKELETON (self->terminal_intent),
                                         connection,
                                         path,
                                         error))
    return FALSE;

  return TRUE;
}

static void
ptyxis_application_dbus_unregister (GApplication    *app,
                                    GDBusConnection *connection,
                                    const char      *path)
{
  PtyxisApplication *self = PTYXIS_APPLICATION (app);

  if (self->terminal_intent != NULL &&
      g_dbus_interface_skeleton_has_connection (G_DBUS_INTERFACE_SKELETON (self->terminal_intent),
                                                connection))
    g_dbus_interface_skeleton_unexport_from_connection (G_DBUS_INTERFACE_SKELETON (self->terminal_intent),
                                                        connection);

  g_clear_object (&self->terminal_intent);

  G_APPLICATION_CLASS (ptyxis_application_parent_class)->dbus_unregister (app, connection, path);
}

static void
ptyxis_application_get_property (GObject    *object,
                                 guint       prop_id,
                                 GValue     *value,
                                 GParamSpec *pspec)
{
  PtyxisApplication *self = PTYXIS_APPLICATION (object);

  switch (prop_id)
    {
    case PROP_CONTAINERS:
      g_value_take_object (value, ptyxis_application_list_containers (self));
      break;

    case PROP_DEFAULT_PROFILE:
      g_value_take_object (value, ptyxis_application_dup_default_profile (self));
      break;

    case PROP_OS_NAME:
      g_value_set_string (value, ptyxis_application_get_os_name (self));
      break;

    case PROP_OVERLAY_SCROLLBARS:
      g_value_set_boolean (value, self->overlay_scrollbars);
      break;

    case PROP_PROFILES:
      g_value_take_object (value, ptyxis_application_list_profiles (self));
      break;

    case PROP_SYSTEM_FONT_NAME:
      g_value_set_string (value, self->system_font_name);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
ptyxis_application_class_init (PtyxisApplicationClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  GApplicationClass *app_class = G_APPLICATION_CLASS (klass);

  object_class->get_property = ptyxis_application_get_property;
  object_class->finalize = ptyxis_application_finalize;

  app_class->activate = ptyxis_application_activate;
  app_class->startup = ptyxis_application_startup;
  app_class->shutdown = ptyxis_application_shutdown;
  app_class->command_line = ptyxis_application_command_line;
  app_class->handle_local_options = ptyxis_application_handle_local_options;
  app_class->open = ptyxis_application_open;
  app_class->dbus_register = ptyxis_application_dbus_register;
  app_class->dbus_unregister = ptyxis_application_dbus_unregister;

  properties[PROP_CONTAINERS] =
    g_param_spec_object ("containers", NULL, NULL,
                         G_TYPE_LIST_MODEL,
                         (G_PARAM_READABLE |
                          G_PARAM_STATIC_STRINGS));

  properties[PROP_DEFAULT_PROFILE] =
    g_param_spec_object ("default-profile", NULL, NULL,
                         PTYXIS_TYPE_PROFILE,
                         (G_PARAM_READABLE |
                          G_PARAM_STATIC_STRINGS));

  properties[PROP_OS_NAME] =
    g_param_spec_string ("os-name", NULL, NULL,
                         NULL,
                         (G_PARAM_READABLE |
                          G_PARAM_STATIC_STRINGS));

  properties [PROP_OVERLAY_SCROLLBARS] =
    g_param_spec_boolean ("overlay-scrollbars", NULL, NULL,
                          FALSE,
                          (G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  properties[PROP_PROFILES] =
    g_param_spec_object ("profiles", NULL, NULL,
                         G_TYPE_LIST_MODEL,
                         (G_PARAM_READABLE |
                          G_PARAM_STATIC_STRINGS));

  properties [PROP_SYSTEM_FONT_NAME] =
    g_param_spec_string ("system-font-name",
                         "System Font Name",
                         "System Font Name",
                         "Monospace 11",
                         (G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_properties (object_class, N_PROPS, properties);
}

static void
ptyxis_application_init (PtyxisApplication *self)
{
  g_autoptr(GString) summary = g_string_new (_("Examples:"));

  static const GOptionEntry main_entries[] = {
    { "preferences", 0, 0, G_OPTION_ARG_NONE, NULL, N_("Show the application preferences") },

    /* Used for new tabs/windows/etc when specified */
    { "working-directory", 'd', 0, G_OPTION_ARG_FILENAME, NULL, N_("Use DIR for --tab, --tab-with-profile, --new-window, or -x"), N_("DIR") },

    /* By default, this implies a new ptyxis instance unless the options
     * below are provided to override that.
     */
    { "execute", 'x', 0, G_OPTION_ARG_STRING, NULL, N_("Command to execute in new window") },

    /* These options all imply we're using a shared Ptyxis instance. We do not support
     * short command options for these to make it easier to sniff them in early args
     * checking from `main.c`.
     */
    { "new-window", 0, 0, G_OPTION_ARG_NONE, NULL, N_("New terminal window") },
    { "tab", 0, 0, G_OPTION_ARG_NONE, NULL, N_("New terminal tab in active window") },
    { "tab-with-profile", 0, 0, G_OPTION_ARG_STRING, NULL, N_("New terminal tab in active window using the profile UUID"), N_("PROFILE_UUID") },

    /* Standalone (single instance mode) */
    { "standalone", 's', 0, G_OPTION_ARG_NONE, NULL, N_("Start a new instance, ignoring existing instances") },

    { "title", 'T', 0, G_OPTION_ARG_STRING, NULL, N_("Set title for new tab") },
    { "maximize", 0, 0, G_OPTION_ARG_NONE, NULL, N_("Maximize a newly created window") },
    { "fullscreen", 0, 0, G_OPTION_ARG_NONE, NULL, N_("Fullscreen a newly created window") },

    /* Import a custom .palette file. This works like dragging the file onto preferences */
    { "import-palette", 0, 0, G_OPTION_ARG_STRING, NULL, N_("Import a Ptyxis palette file"), N_("FILE") },

    { NULL }
  };

  g_string_append_c (summary, '\n');
  g_string_append_c (summary, '\n');
  g_string_append_printf (summary, "  %s\n", _("Run Separate Instance"));
  g_string_append (summary, "    ptyxis -s\n");

  g_string_append_c (summary, '\n');
  g_string_append_printf (summary, "  %s\n", _("Open Preferences"));
  g_string_append (summary, "    ptyxis --preferences\n");

  g_string_append_c (summary, '\n');
  g_string_append_printf (summary, "  %s\n", _("Run Custom Command in New Window"));
  g_string_append (summary, "    ptyxis -x \"bash -c 'sleep 3'\"\n");
  g_string_append (summary, "    ptyxis -- bash -c 'sleep 3'\n");

  g_string_append_c (summary, '\n');
  g_string_append_printf (summary, "  %s\n", _("Import a custom palette"));
  g_string_append (summary, "    ptyxis --import-palette my.palette");

  g_application_set_option_context_parameter_string (G_APPLICATION (self), _("[-- COMMAND ARGUMENTS]"));
  g_application_add_main_option_entries (G_APPLICATION (self), main_entries);
  g_application_set_option_context_summary (G_APPLICATION (self), summary->str);

  self->system_font_name = g_strdup ("Monospace 11");
  self->session = ptyxis_session_new ();
}

static void
ptyxis_application_edit_profile (GSimpleAction *action,
                                      GVariant      *param,
                                      gpointer       user_data)
{
  PtyxisApplication *self = user_data;
  g_autoptr(PtyxisProfile) profile = NULL;
  const char *profile_uuid;

  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (param != NULL);
  g_assert (g_variant_is_of_type (param, G_VARIANT_TYPE_STRING));

  profile_uuid = g_variant_get_string (param, NULL);

  if ((profile = ptyxis_application_dup_profile (self, profile_uuid)))
    {
      PtyxisWindow *parent = _ptyxis_application_get_current_window (self);
      PtyxisPreferencesWindow *dialog;

      dialog = ptyxis_preferences_window_present (GTK_WIDGET (parent),
                                                  parent != NULL &&
                                                  gtk_widget_get_width (GTK_WIDGET (parent)) <= 400);
      ptyxis_preferences_window_edit_profile (dialog, profile);
    }
}

static char *
generate_debug_info (PtyxisApplication *self)
{
  GString *str = g_string_new (NULL);
  g_autoptr(GListModel) containers = NULL;
  g_autofree char *flatpak_info = NULL;
  g_autofree char *gtk_theme_name= NULL;
  g_autofree char *os_release = NULL;
  GtkSettings *gtk_settings;
  GList *windows = gtk_application_get_windows (GTK_APPLICATION (self));
  GdkDisplay *display = gdk_display_get_default ();
  const char *os_name = ptyxis_application_get_os_name (self);
  const char *vte_sh_path = "/etc/profile.d/vte.sh";
  const char *etc_os_release = "/etc/os-release";
  const char *desktop_session = g_getenv ("DESKTOP_SESSION");
  struct utsname u;
  guint n_items;
  guint id = 0;

  g_string_append_printf (str, "%s %s (%s)\n",
                          ptyxis_app_name (),
                          PACKAGE_VERSION,
                          PTYXIS_BUILD_IDENTIFIER);
  g_string_append_c (str, '\n');

  g_string_append_printf (str, "Operating System: %s\n", os_name);
  g_string_append_c (str, '\n');

  if (uname (&u) == 0)
    {
      g_string_append_printf (str, "uname.sysname = %s\n", u.sysname);
      g_string_append_printf (str, "uname.release = %s\n", u.release);
      g_string_append_printf (str, "uname.version = %s\n", u.version);
      g_string_append_printf (str, "uname.machine = %s\n", u.machine);
    }

  g_string_append_c (str, '\n');
  g_string_append_printf (str,
                          "Agent: running %s\n",
                          self->client_is_fallback ? "in sandbox" : "on host");

  g_string_append_c (str, '\n');
  g_string_append_printf (str,
                          "Desktop Session: %s\n",
                          desktop_session ? desktop_session : "Unspecified");

  g_string_append_c (str, '\n');
  g_string_append_printf (str,
                          "GLib: %d.%d.%d (compiled against %d.%d.%d)\n",
                          glib_major_version,
                          glib_minor_version,
                          glib_micro_version,
                          GLIB_MAJOR_VERSION,
                          GLIB_MINOR_VERSION,
                          GLIB_MICRO_VERSION);
  g_string_append_printf (str,
                          "GTK: %d.%d.%d (compiled against %d.%d.%d)\n",
                          gtk_get_major_version (),
                          gtk_get_minor_version (),
                          gtk_get_micro_version (),
                          GTK_MAJOR_VERSION,
                          GTK_MINOR_VERSION,
                          GTK_MICRO_VERSION);
  g_string_append_printf (str,
                          "VTE: %d.%d.%d (compiled against %d.%d.%d) %s\n",
                          vte_get_major_version (),
                          vte_get_minor_version (),
                          vte_get_micro_version (),
                          VTE_MAJOR_VERSION,
                          VTE_MINOR_VERSION,
                          VTE_MICRO_VERSION,
                          vte_get_features ());

  g_string_append_c (str, '\n');
  g_string_append_printf (str, "Display: %s\n", G_OBJECT_TYPE_NAME (display));
  g_string_append_printf (str, "Accessibility: %s\n",
                          ptyxis_settings_get_enable_a11y (self->settings) ? "Yes" : "No");

  gtk_settings = gtk_settings_get_default ();
  g_object_get (gtk_settings, "gtk-theme-name", &gtk_theme_name, NULL);
  g_string_append_c (str, '\n');
  g_string_append_printf (str, "GTK Theme: %s\n", gtk_theme_name);
  g_string_append_printf (str, "System Font: %s\n", self->system_font_name);

  if (ptyxis_settings_get_use_system_font (self->settings))
    {
      g_string_append (str, "Font: -- Using System Font --\n");
    }
  else
    {
      g_autofree char *font_name = ptyxis_settings_dup_font_name (self->settings);
      g_string_append_printf (str, "Font: %s\n", font_name);
    }

  for (const GList *iter = windows; iter; iter = iter->next)
    {
      g_autoptr(GListModel) pages = NULL;
      GtkWindow *window = iter->data;
      GskRenderer *renderer;
      GdkSurface *surface;
      GdkMonitor *monitor;
      GdkRectangle geom;
      guint n_pages;

      if (!PTYXIS_IS_WINDOW (window))
        continue;

      pages = ptyxis_window_list_pages (PTYXIS_WINDOW (window));
      n_pages = g_list_model_get_n_items (pages);

      renderer = gtk_native_get_renderer (GTK_NATIVE (window));
      surface = gtk_native_get_surface (GTK_NATIVE (window));
      monitor = gdk_display_get_monitor_at_surface (display, surface);

      gdk_monitor_get_geometry (monitor, &geom);

      g_string_append_c (str, '\n');
      g_string_append_printf (str, "window[%u].n_tabs = %u\n",
                              id, n_pages);
      g_string_append_printf (str, "window[%u].renderer = %s\n",
                              id, G_OBJECT_TYPE_NAME (renderer));
      g_string_append_printf (str, "window[%u].scale = %lf\n",
                              id, gdk_surface_get_scale (surface));
      g_string_append_printf (str, "window[%u].scale_factor = %d\n",
                              id, gdk_surface_get_scale_factor (surface));
      g_string_append_printf (str, "window[%u].monitor.geometry = %d,%d %d×%d\n",
                              id, geom.x, geom.y, geom.width, geom.height);
      g_string_append_printf (str, "window[%u].monitor.refresh_rate = %u\n",
                              id, gdk_monitor_get_refresh_rate (monitor));

      id++;
    }

#if DEVELOPMENT_BUILD
  g_string_append_c (str, '\n');
  g_string_append (str, "** DEVELOPMENT BUILD **\n");
#endif

  g_string_append_c (str, '\n');
  g_string_append_printf (str, "App ID: %s\n", APP_ID);

  if (ptyxis_get_process_kind () == PTYXIS_PROCESS_KIND_FLATPAK)
    vte_sh_path = "/var/run/host/etc/profile.d/vte.sh";

  g_string_append_c (str, '\n');
  g_string_append_printf (str, "%s %s\n",
                          vte_sh_path,
                          g_file_test (vte_sh_path, G_FILE_TEST_EXISTS) ? "exists" : "missing");

  g_string_append_c (str, '\n');
  g_string_append (str, "Containers:\n");

  containers = ptyxis_application_list_containers (self);
  n_items = g_list_model_get_n_items (containers);

  for (guint i = 0; i < n_items; i++)
    {
      g_autoptr(PtyxisIpcContainer) container = g_list_model_get_item (containers, i);

      if (g_strcmp0 ("session", ptyxis_ipc_container_get_id (container)) == 0)
        continue;

      g_string_append_printf (str,
                              "  • %s (%s)\n",
                              ptyxis_ipc_container_get_display_name (container),
                              ptyxis_ipc_container_get_provider (container));
    }

  if (g_file_get_contents ("/.flatpak-info", &flatpak_info, NULL, NULL))
    {
      g_string_append_c (str, '\n');
      g_string_append (str, flatpak_info);

      etc_os_release = "/var/run/host/etc/os-release";
    }

  if (g_file_get_contents (etc_os_release, &os_release, NULL, NULL))
    {
      g_string_append_c (str, '\n');
      g_string_append (str, os_release);
    }

  return g_string_free (str, FALSE);
}

static void
ptyxis_application_about (GSimpleAction *action,
                               GVariant      *param,
                               gpointer       user_data)
{
  static const char *developers[] = {"Christian Hergert", NULL};
  static const char *artists[] = {"Jakub Steiner", NULL};
  PtyxisApplication *self = user_data;
  GtkWindow *window = NULL;
  g_autofree char *debug_info = NULL;

  g_assert (PTYXIS_IS_APPLICATION (self));

  window = gtk_application_get_active_window (GTK_APPLICATION (self));
  debug_info = generate_debug_info (self);

  adw_show_about_dialog (GTK_WIDGET (window),
                         "application-icon", PACKAGE_ICON_NAME,
                         "application-name", ptyxis_app_name (),
                         "artists", artists,
                         "copyright", "© 2023-2024 Christian Hergert, et al.",
                         "debug-info", debug_info,
                         "developer-name", "Christian Hergert",
                         "developers", developers,
                         "issue-url", "https://gitlab.gnome.org/chergert/ptyxis/issues",
                         "license-type", GTK_LICENSE_GPL_3_0,
                         "translator-credits", _("translator-credits"),
                         "version", PACKAGE_VERSION,
                         "website", "https://gitlab.gnome.org/chergert/ptyxis",
                         NULL);
}

static void
ptyxis_application_new_window (GSimpleAction *action,
                                           GVariant      *param,
                                           gpointer       user_data)
{
  PtyxisApplication *self = user_data;
  PtyxisWindow *window;
  gboolean has_windows = FALSE;

  g_assert (!action || G_IS_SIMPLE_ACTION (action));
  g_assert (PTYXIS_IS_APPLICATION (self));

  for (const GList *windows = gtk_application_get_windows (GTK_APPLICATION (self));
       windows != NULL;
       windows = windows->next)
    {
      if (PTYXIS_IS_WINDOW (windows->data))
        {
          has_windows = TRUE;
          break;
        }
    }

  /* If no windows exist yet, attempt to restore the previous session before
   * opening a blank window. GNOME Shell sends ActivateAction("new-window")
   * rather than Activate() when launching Ptyxis from the dock, which
   * bypasses the activate() vfunc where session restore normally occurs. */
  if (!has_windows && _ptyxis_application_restore_session (self))
    return;

  window = ptyxis_window_new ();
  gtk_application_add_window (GTK_APPLICATION (self), GTK_WINDOW (window));
  gtk_window_present (GTK_WINDOW (window));
}

static void
ptyxis_application_new_tab (GSimpleAction *action,
                                        GVariant      *param,
                                        gpointer       user_data)
{
  PtyxisApplication *self = user_data;
  g_autoptr(PtyxisProfile) profile = NULL;
  PtyxisWindow *window;
  PtyxisTab *tab;

  g_assert (!action || G_IS_SIMPLE_ACTION (action));
  g_assert (PTYXIS_IS_APPLICATION (self));

  window = _ptyxis_application_get_current_window (self);

  if (window == NULL)
    window = ptyxis_window_new_empty ();

  profile = ptyxis_application_dup_default_profile (self);
  tab = ptyxis_tab_new (profile);

  ptyxis_window_add_tab (window, tab);
  ptyxis_window_set_active_tab (window, tab);

  gtk_window_present (GTK_WINDOW (window));
}

/**
 * ptyxis_application_list_profiles:
 * @self: a #PtyxisApplication
 *
 * Gets a #GListModel or profiles that are available to the application.
 *
 * The resulting #GListModel will update as profiles are created or deleted.
 *
 * Returns: (transfer full) (not nullable): a #GListModel
 */
GListModel *
ptyxis_application_list_profiles (PtyxisApplication *self)
{
  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  return g_object_ref (G_LIST_MODEL (self->profiles));
}

/**
 * ptyxis_application_dup_default_profile:
 * @self: a #PtyxisApplication
 *
 * Gets the default profile for the application.
 *
 * Returns: (transfer full): a #PtyxisProfile
 */
PtyxisProfile *
ptyxis_application_dup_default_profile (PtyxisApplication *self)
{
  g_autoptr(PtyxisProfile) new_profile = NULL;
  g_autoptr(GListModel) profiles = NULL;
  g_autofree char *default_profile_uuid = NULL;
  guint n_items;

  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  default_profile_uuid = ptyxis_settings_dup_default_profile_uuid (self->settings);
  profiles = ptyxis_application_list_profiles (self);
  n_items = g_list_model_get_n_items (profiles);

  for (guint i = 0; i < n_items; i++)
    {
      g_autoptr(PtyxisProfile) profile = g_list_model_get_item (profiles, i);
      const char *profile_uuid = ptyxis_profile_get_uuid (profile);

      if (g_strcmp0 (profile_uuid, default_profile_uuid) == 0)
        return g_steal_pointer (&profile);
    }

  if (n_items > 0)
    return g_list_model_get_item (profiles, 0);

  new_profile = ptyxis_profile_new (NULL);

  g_assert (new_profile != NULL);
  g_assert (PTYXIS_IS_PROFILE (new_profile));
  g_assert (ptyxis_profile_get_uuid (new_profile) != NULL);

  ptyxis_application_add_profile (self, new_profile);
  ptyxis_application_set_default_profile (self, new_profile);

  return g_steal_pointer (&new_profile);
}

void
ptyxis_application_set_default_profile (PtyxisApplication *self,
                                        PtyxisProfile     *profile)
{
  g_return_if_fail (PTYXIS_IS_APPLICATION (self));
  g_return_if_fail (PTYXIS_IS_PROFILE (profile));

  ptyxis_settings_set_default_profile_uuid (self->settings,
                                            ptyxis_profile_get_uuid (profile));
}

void
ptyxis_application_add_profile (PtyxisApplication *self,
                                PtyxisProfile     *profile)
{
  g_return_if_fail (PTYXIS_IS_APPLICATION (self));

  ptyxis_settings_add_profile_uuid (self->settings,
                                    ptyxis_profile_get_uuid (profile));
}

void
ptyxis_application_remove_profile (PtyxisApplication *self,
                                   PtyxisProfile     *profile)
{
  g_return_if_fail (PTYXIS_IS_APPLICATION (self));
  g_return_if_fail (PTYXIS_IS_PROFILE (profile));

  ptyxis_settings_remove_profile_uuid (self->settings,
                                       ptyxis_profile_get_uuid (profile));
}

PtyxisProfile *
ptyxis_application_dup_profile (PtyxisApplication *self,
                                const char        *profile_uuid)
{
  g_autoptr(GListModel) model = NULL;
  guint n_items;

  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  if (ptyxis_str_empty0 (profile_uuid))
    return ptyxis_application_dup_default_profile (self);

  model = ptyxis_application_list_profiles (self);
  n_items = g_list_model_get_n_items (model);

  for (guint i = 0; i < n_items; i++)
    {
      g_autoptr(PtyxisProfile) profile = g_list_model_get_item (model, i);

      if (g_strcmp0 (profile_uuid, ptyxis_profile_get_uuid (profile)) == 0)
        return g_steal_pointer (&profile);
    }

  /* We don't want to inflate profiles that no longer exist
   * so fallback to using the default profile.
   */
  return ptyxis_application_dup_default_profile (self);
}

gboolean
ptyxis_application_control_is_pressed (PtyxisApplication *self)
{
  GdkDisplay *display = gdk_display_get_default ();
  GdkSeat *seat = gdk_display_get_default_seat (display);
  GdkDevice *keyboard = gdk_seat_get_keyboard (seat);
  GdkModifierType modifiers = gdk_device_get_modifier_state (keyboard) & gtk_accelerator_get_default_mod_mask ();

  return !!(modifiers & GDK_CONTROL_MASK);
}

const char *
ptyxis_application_get_system_font_name (PtyxisApplication *self)
{
  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  return self->system_font_name;
}

/**
 * ptyxis_application_list_containers:
 * @self: a #PtyxisApplication
 *
 * Gets a #GListModel of #PtyxisIpcContainer.
 *
 * Returns: (transfer full) (not nullable): a #GListModel
 */
GListModel *
ptyxis_application_list_containers (PtyxisApplication *self)
{
  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  return g_object_ref (G_LIST_MODEL (self->client));
}

PtyxisIpcContainer *
ptyxis_application_lookup_container (PtyxisApplication *self,
                                     const char        *container_id)
{
  g_autoptr(GListModel) model = NULL;
  guint n_items;

  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  if (ptyxis_str_empty0 (container_id))
    return NULL;

  model = ptyxis_application_list_containers (self);
  n_items = g_list_model_get_n_items (model);

  for (guint i = 0; i < n_items; i++)
    {
      g_autoptr(PtyxisIpcContainer) container = g_list_model_get_item (model, i);
      const char *id = ptyxis_ipc_container_get_id (container);

      if (g_strcmp0 (id, container_id) == 0)
        return g_steal_pointer (&container);
    }

  return NULL;
}

PtyxisSettings *
ptyxis_application_get_settings (PtyxisApplication *self)
{
  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  return self->settings;
}

/**
 * ptyxis_application_get_shortcuts:
 * @self: a #PtyxisApplication
 *
 * Gets the shortcuts for the application.
 *
 * Returns: (transfer none) (not nullable): a #PtyxisShortcuts
 */
PtyxisShortcuts *
ptyxis_application_get_shortcuts (PtyxisApplication *self)
{
  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  return self->shortcuts;
}

void
ptyxis_application_report_error (PtyxisApplication *self,
                                 GType              subsystem,
                                 const GError      *error)
{
  g_return_if_fail (PTYXIS_IS_APPLICATION (self));

  /* TODO: We probably want to provide some feedback if we fail to
   *       run in a number of scenarios. And this will also let us
   *       do some deduplication of repeated error messages once
   *       we start showing errors to users.
   */

  g_debug ("%s: %s[%u]: %s",
           g_type_name (subsystem),
           g_quark_to_string (error->domain),
           error->code,
           error->message);
}

DexFuture *
ptyxis_application_create_pty (PtyxisApplication *self)
{
  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  return ptyxis_client_create_pty (self->client);
}

DexFuture *
ptyxis_application_spawn (PtyxisApplication  *self,
                          PtyxisIpcContainer *container,
                          PtyxisProfile      *profile,
                          const char         *tab_uuid,
                          const char         *directory,
                          VtePty             *pty,
                          const char * const *argv,
                          const char * const *env)
{
  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  return ptyxis_client_spawn (self->client, container, profile, tab_uuid, directory, pty, argv, env);
}

static void
ptyxis_application_focus_tab_by_uuid (GSimpleAction *action,
                                           GVariant      *param,
                                           gpointer       user_data)
{
  PtyxisApplication *self = user_data;
  const char *uuid;

  g_assert (PTYXIS_IS_APPLICATION (self));
  g_assert (param != NULL);
  g_assert (g_variant_is_of_type (param, G_VARIANT_TYPE_STRING));

  uuid = g_variant_get_string (param, NULL);

  g_debug ("Looking for tab \"%s\"", uuid);

  for (const GList *windows = gtk_application_get_windows (GTK_APPLICATION (self));
       windows != NULL;
       windows = windows->next)
    {
      if (PTYXIS_IS_WINDOW (windows->data))
        {
          if (ptyxis_window_focus_tab_by_uuid (windows->data, uuid))
            break;
        }
    }
}

/**
 * ptyxis_application_find_container_by_name:
 * @self: a #PtyxisApplication
 *
 * Locates the container by runtime/name.
 *
 * Returns: (transfer full) (nullable): a container or %NULL
 */
PtyxisIpcContainer *
ptyxis_application_find_container_by_name (PtyxisApplication *self,
                                           const char        *runtime,
                                           const char        *name)
{
  g_autoptr(GListModel) model = NULL;
  guint n_items;

  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  if (runtime == NULL || name == NULL)
    return NULL;

  model = ptyxis_application_list_containers (self);
  n_items = g_list_model_get_n_items (model);

  for (guint i = 0; i < n_items; i++)
    {
      g_autoptr(PtyxisIpcContainer) container = g_list_model_get_item (model, i);

      if (g_strcmp0 (runtime, ptyxis_ipc_container_get_provider (container)) == 0 &&
          g_strcmp0 (name, ptyxis_ipc_container_get_display_name (container)) == 0)
        return g_steal_pointer (&container);
    }

  return NULL;
}

const char *
ptyxis_application_get_os_name (PtyxisApplication *self)
{
  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  return ptyxis_client_get_os_name (self->client);
}

void
ptyxis_application_save_session (PtyxisApplication *self)
{
  g_return_if_fail (PTYXIS_IS_APPLICATION (self));

  dex_future_disown (ptyxis_session_save (self->session, self));
}

gboolean
ptyxis_application_get_overlay_scrollbars (PtyxisApplication *self)
{
  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), FALSE);

  return self->overlay_scrollbars;
}

const char *
ptyxis_application_get_user_data_dir (PtyxisApplication *self)
{
  g_return_val_if_fail (PTYXIS_IS_APPLICATION (self), NULL);

  return ptyxis_client_get_user_data_dir (self->client);
}

static void
ptyxis_application_make_default (GSimpleAction *action,
                                      GVariant      *param,
                                      gpointer       user_data)
{
  g_assert (PTYXIS_IS_APPLICATION (user_data));

  ptyxis_make_default ();
}

typedef void (*ActionRequestCallback) (GSimpleAction *, GVariant *, gpointer);

DEX_DEFINE_CLOSURE_TYPE (ActionRequest, action_request,
                         DEX_DEFINE_CLOSURE_OBJECT (GSimpleAction, action),
                         DEX_DEFINE_CLOSURE_POINTER (GVariant *, parameter, g_variant_unref),
                         DEX_DEFINE_CLOSURE_VALUE (ActionRequestCallback, callback))

static void
ptyxis_application_action_request (PtyxisApplication *self,
                                   gpointer           data)
{
  ActionRequest *request = data;

  request->callback (request->action, request->parameter, self);
}

static void
ptyxis_application_queue_about (GSimpleAction *action,
                                GVariant      *param,
                                gpointer       user_data)
{
  ActionRequest *request = action_request_new ();

  request->action = action ? g_object_ref (action) : NULL;
  request->parameter = param ? g_variant_ref (param) : NULL;
  request->callback = ptyxis_application_about;

  _ptyxis_application_queue_request (user_data,
                                     ptyxis_application_action_request,
                                     request,
                                     (GDestroyNotify)action_request_free);
}

static void
ptyxis_application_queue_edit_profile (GSimpleAction *action,
                                       GVariant      *param,
                                       gpointer       user_data)
{
  ActionRequest *request = action_request_new ();

  request->action = action ? g_object_ref (action) : NULL;
  request->parameter = param ? g_variant_ref (param) : NULL;
  request->callback = ptyxis_application_edit_profile;

  _ptyxis_application_queue_request (user_data,
                                     ptyxis_application_action_request,
                                     request,
                                     (GDestroyNotify)action_request_free);
}

static void
ptyxis_application_queue_make_default (GSimpleAction *action,
                                       GVariant      *param,
                                       gpointer       user_data)
{
  ActionRequest *request = action_request_new ();

  request->action = action ? g_object_ref (action) : NULL;
  request->parameter = param ? g_variant_ref (param) : NULL;
  request->callback = ptyxis_application_make_default;

  _ptyxis_application_queue_request (user_data,
                                     ptyxis_application_action_request,
                                     request,
                                     (GDestroyNotify)action_request_free);
}

static void
ptyxis_application_queue_new_window (GSimpleAction *action,
                                     GVariant      *param,
                                     gpointer       user_data)
{
  ActionRequest *request = action_request_new ();

  request->action = action ? g_object_ref (action) : NULL;
  request->parameter = param ? g_variant_ref (param) : NULL;
  request->callback = ptyxis_application_new_window;

  _ptyxis_application_queue_request (user_data,
                                     ptyxis_application_action_request,
                                     request,
                                     (GDestroyNotify)action_request_free);
}

static void
ptyxis_application_queue_new_tab (GSimpleAction *action,
                                  GVariant      *param,
                                  gpointer       user_data)
{
  ActionRequest *request = action_request_new ();

  request->action = action ? g_object_ref (action) : NULL;
  request->parameter = param ? g_variant_ref (param) : NULL;
  request->callback = ptyxis_application_new_tab;

  _ptyxis_application_queue_request (user_data,
                                     ptyxis_application_action_request,
                                     request,
                                     (GDestroyNotify)action_request_free);
}

static void
ptyxis_application_queue_preferences (GSimpleAction *action,
                                      GVariant      *param,
                                      gpointer       user_data)
{
  ActionRequest *request = action_request_new ();

  request->action = action ? g_object_ref (action) : NULL;
  request->parameter = param ? g_variant_ref (param) : NULL;
  request->callback = ptyxis_application_preferences;

  _ptyxis_application_queue_request (user_data,
                                     ptyxis_application_action_request,
                                     request,
                                     (GDestroyNotify)action_request_free);
}

static void
ptyxis_application_queue_focus_tab_by_uuid (GSimpleAction *action,
                                            GVariant      *param,
                                            gpointer       user_data)
{
  ActionRequest *request = action_request_new ();

  request->action = action ? g_object_ref (action) : NULL;
  request->parameter = param ? g_variant_ref (param) : NULL;
  request->callback = ptyxis_application_focus_tab_by_uuid;

  _ptyxis_application_queue_request (user_data,
                                     ptyxis_application_action_request,
                                     request,
                                     (GDestroyNotify)action_request_free);
}

static void
ptyxis_application_add_actions (PtyxisApplication *self)
{
  static const GActionEntry action_entries[] = {
    { "about", ptyxis_application_queue_about },
    { "edit-profile", ptyxis_application_queue_edit_profile, "s" },
    { "preferences", ptyxis_application_queue_preferences },
    { "focus-tab-by-uuid", ptyxis_application_queue_focus_tab_by_uuid, "s" },
    { "new-window", ptyxis_application_queue_new_window },
    { "new-tab", ptyxis_application_queue_new_tab },
    { "make-default", ptyxis_application_queue_make_default },
  };

  g_action_map_add_action_entries (G_ACTION_MAP (self),
                                   action_entries,
                                   G_N_ELEMENTS (action_entries),
                                   self);
}
