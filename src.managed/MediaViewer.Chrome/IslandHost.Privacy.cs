// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;

namespace MediaViewer.Chrome;

/// <summary>
/// #604 "What this file reveals" (docs/design/06): the strip at the top of the
/// Metadata pane's Summary. The core decides the findings (meta/privacy.h) and
/// native pushes them as meta::privacy_table text (SetMetaPrivacy). Each row
/// that the file itself can drop has Remove, confirmed in the pane the way the
/// Location row's Remove is (#352); Save a copy writes a new file beside this
/// one. The Mac draws the same rows from the same table (PrivacyStrip.swift).
/// </summary>
public static partial class IslandHost
{
    private readonly record struct PrivacyRow(int Kind, string Title, string Value, string Source,
                                              bool Removable, bool CopyDrops);

    private static List<PrivacyRow> _privacy = new();
    private static bool _privacyCopyBusy;
    // The kind whose Remove is being confirmed; -2 when none.
    private static int _privacyConfirm = -2;

    /// <summary>
    /// In: ChromeTableArgs, UTF-8 "kind\ttitle\tvalue\tsource\tflags" lines
    /// (flags: 'r' removable, 'c' a copy drops it); Reserved is 1 while a copy
    /// is being written.
    /// </summary>
    public static int SetMetaPrivacy(IntPtr arg, int sizeBytes)
    {
        try
        {
            if (arg == IntPtr.Zero || sizeBytes < TableArgsSize) return unchecked((int)0x80070057);
            ChromeTableArgs a = Marshal.PtrToStructure<ChromeTableArgs>(arg);
            string text = a.Utf8 == 0 || a.Length <= 0
                ? ""
                : Marshal.PtrToStringUTF8(checked((IntPtr)a.Utf8), a.Length) ?? "";
            var rows = new List<PrivacyRow>();
            foreach (string line in text.Split('\n'))
            {
                string[] f = line.Split('\t');
                if (f.Length < 5 || !int.TryParse(f[0], out int kind)) continue;
                rows.Add(new PrivacyRow(kind, f[1], f[2], f[3], f[4].Contains('r'), f[4].Contains('c')));
            }
            bool busy = a.Reserved != 0;
            if (busy == _privacyCopyBusy && rows.SequenceEqual(_privacy)) return 0;
            _privacy = rows;
            _privacyCopyBusy = busy;
            if (_privacyConfirm != -2 && !rows.Any(r => r.Kind == _privacyConfirm && r.Removable)) _privacyConfirm = -2;
            if (_metaPaneVisible) RenderMeta();
            return 0;
        }
        catch (Exception ex)
        {
            System.Diagnostics.Debug.WriteLine(ex);
            return unchecked((int)0x80004005);
        }
    }

    // Esc in the pane while a Remove is being confirmed: it closes (SetMetaEdit).
    private static bool DropPrivacyConfirm()
    {
        if (_privacyConfirm == -2) return false;
        _privacyConfirm = -2;
        return true;
    }

    // Null when the file reveals nothing the core lists.
    private static FrameworkElement? BuildPrivacyStrip()
    {
        if (_privacy.Count == 0) return null;
        var box = new StackPanel { Spacing = Space(8) };
        TextBlock head = Text("What this file reveals", Title, TypeBody);
        AutomationProperties_SetName(head, "What this file reveals");
        box.Children.Add(head);
        foreach (PrivacyRow f in _privacy)
        {
            Grid row = MetaRowGrid();
            row.Children.Add(Text(f.Title, Body, TypeBody));
            TextBlock v = Text(f.Value, Title, TypeBody, maxLines: 3);
            Selectable(v);
            if (f.Source.Length > 0) ToolTipService.SetToolTip(v, f.Source);
            Grid.SetColumn(v, 1);
            row.Children.Add(v);
            if (f.Removable)
            {
                PrivacyRow captured = f;
                Button remove = MetaQuiet("Remove", () =>
                {
                    _privacyConfirm = captured.Kind;
                    RenderMeta();
                }, tip: "Remove it from this file. Revert all can bring it back until you quit.",
                   name: "Remove " + f.Title.ToLowerInvariant());
                Grid.SetColumn(remove, 2);
                row.Children.Add(remove);
            }
            else if (f.CopyDrops)
            {
                TextBlock only = Text("copy only", ChromeColour.Disabled, TypeCaption);
                only.VerticalAlignment = VerticalAlignment.Center;
                ToolTipService.SetToolTip(only, "Only a copy can leave this out: this file is never rewritten for it");
                Grid.SetColumn(only, 2);
                row.Children.Add(only);
            }
            AutomationProperties_SetName(row, f.Title + ": " + f.Value);
            box.Children.Add(row);
            if (f.Removable && _privacyConfirm == f.Kind) box.Children.Add(BuildPrivacyConfirm(f));
        }
        var foot = new Grid { ColumnSpacing = Space(8) };
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
        foot.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
        if (_privacy.Any(r => !r.Removable && !r.CopyDrops))
        {
            TextBlock note = Text("Rows without a button stay in a copy too.", Body, TypeCaption);
            note.VerticalAlignment = VerticalAlignment.Center;
            foot.Children.Add(note);
        }
        if (_privacy.Any(r => r.CopyDrops))
        {
            Button copy = MetaQuiet(_privacyCopyBusy ? "Saving…" : "Save a copy without these",
                                    () => Send(Command.PrivacyCopy),
                                    tip: "Writes a new file beside this one without what it can leave out. This file is not changed.",
                                    enabled: !_privacyCopyBusy);
            Grid.SetColumn(copy, 1);
            foot.Children.Add(copy);
        }
        if (foot.Children.Count > 0) box.Children.Add(foot);
        box.Children.Add(new Border { Height = 1, Background = Brush(Hairline), Margin = Pad(0, 4, 0, 4) });
        return box;
    }

    // "Remove <what> from this file?" under its row; Cancel first and focused,
    // as BuildLocationConfirm.
    private static FrameworkElement BuildPrivacyConfirm(PrivacyRow f)
    {
        var box = new StackPanel
        {
            Spacing = Space(8),
            Padding = Pad(12),
            Margin = MetaValueInset,
            Background = Brush(ChromeColour.Surface),
            CornerRadius = Corner(8),
        };
        string question = "Remove " + f.Title.ToLowerInvariant() + " from this file?";
        box.Children.Add(Text(question, Title, TypeBody, bold: true));
        box.Children.Add(Text(RemoveLocationMessage, Body, TypeSmall));
        AutomationProperties_SetName(box, question + " " + RemoveLocationMessage);
        Button cancel = MetaButton("Cancel", () =>
        {
            _privacyConfirm = -2;
            RenderMeta();
        }, tip: "Esc");
        Button remove = MetaButton("Remove", () =>
        {
            _privacyConfirm = -2;
            Send(Command.PrivacyRemove, f.Kind);
            RenderMeta();
        });
        AutomationProperties_SetName(remove, "Remove " + f.Title.ToLowerInvariant());
        StackPanel buttons = Row(cancel, remove);
        buttons.Margin = new Thickness(-Space(8), 0, 0, 0);
        box.Children.Add(buttons);
        cancel.Loaded += (_, _) =>
        {
            try
            {
                cancel.Focus(FocusState.Keyboard);
            }
            catch (Exception ex)
            {
                System.Diagnostics.Debug.WriteLine(ex);
            }
        };
        return box;
    }
}
