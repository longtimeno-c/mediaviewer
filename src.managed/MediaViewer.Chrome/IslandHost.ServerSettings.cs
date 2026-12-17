// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Text.Json;
using MediaViewer.Interop;
using MediaViewer.Shared;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;

namespace MediaViewer.Chrome;

// Settings → Servers (the Mac's SettingsView.swift ServerSharesSection): each paired server with
// its state, what it lets this PC do and whether it may be administered from here, with
// Administer… (the same sheet as the folder tree's right-click) and Forget… (asked in place: a
// ContentDialog cannot open in the island). Filled from mv_remote_servers_json, which never blocks.
public static partial class IslandHost
{
    private static StackPanel? _serverSettings;
    private static string _serverForgetting = "";

    private static void AddServerSettings(StackPanel view)
    {
        _serverSettings = new StackPanel { Spacing = Space(8) };
        view.Children.Add(_serverSettings);
        RefreshServerSettings();
    }

    private static void RefreshServerSettings()
    {
        if (_serverSettings is null) return;
        var rows = new List<(string Name, string Key, string State, string Role, string Admin)>();
        try
        {
            using JsonDocument doc = JsonDocument.Parse(RemoteNative.ServersJson());
            foreach (JsonElement e in doc.RootElement.EnumerateArray())
            {
                string Field(string k) => e.TryGetProperty(k, out JsonElement v) && v.ValueKind == JsonValueKind.String
                    ? v.GetString() ?? "" : "";
                if (IsRemoteKey(Field("key"))) rows.Add((Field("name"), Field("key"), Field("state"), Field("role"), Field("admin")));
            }
        }
        catch (JsonException) { return; }
        _serverSettings.Children.Clear();
        if (rows.Count == 0) return;  // nothing paired: no section
        _serverSettings.Children.Add(SettingsSection("Servers"));
        foreach (var (name, key, state, role, admin) in rows)
        {
            var buttons = new StackPanel { Orientation = Orientation.Horizontal, Spacing = Space(8) };
            if (_serverForgetting == key)
            {
                Button keep = SettingsButton("Cancel", () =>
                {
                    _serverForgetting = "";
                    RefreshServerSettings();
                });
                Button forget = SettingsButton("Forget " + name, () =>
                {
                    _serverForgetting = "";
                    RemoteNative.Forget(key);
                    _remoteGen = ulong.MaxValue;
                    RefreshServerSettings();
                }, accent: true);
                buttons.Children.Add(keep);
                buttons.Children.Add(forget);
            }
            else
            {
                Button administer = SettingsButton("Administer…", () => OpenServerAdmin(key, name));
                administer.IsEnabled = state == "online";
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(administer, "Administer " + name);
                Button forget = SettingsButton("Forget…", () =>
                {
                    _serverForgetting = key;
                    RefreshServerSettings();
                });
                Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(forget, "Forget " + name);
                buttons.Children.Add(administer);
                buttons.Children.Add(forget);
            }
            string detail = _serverForgetting == key
                ? "This PC forgets the server and its kept listings. Its folders stay on the server; pairing again "
                  + "needs a new code from it, and its owner removes this PC there."
                : ServerAdminWords.ServerRowDetail(state, role, admin);
            _serverSettings.Children.Add(SettingsRow(name, detail, buttons, keepName: true));
        }
    }
}
