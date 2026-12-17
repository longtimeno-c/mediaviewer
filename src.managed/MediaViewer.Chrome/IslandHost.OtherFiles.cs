// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
using System.Collections.ObjectModel;
using System.Diagnostics;
using MediaViewer.Interop;
using MediaViewer.Shared;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;

namespace MediaViewer.Chrome;

/// <summary>
/// docs/design/10 "Other files": the gallery's last section, the folder's files
/// that are neither media nor folders (ABI 0.50 mv_folder_file_*), one row each
/// as Explorer's details view: name, date modified, size. The viewer never opens
/// them; a double-click or Enter hands one to its own app, and the right-click
/// menu shows it in Explorer. Rows are tab stops, so the keyboard reaches them.
/// </summary>
public static partial class IslandHost
{
    private static readonly ObservableCollection<OtherFileVm> OtherFiles = new();
    private static ItemsRepeater? _fileRepeater;
    private static TextBlock? _filesHeader;

    private static void ReloadOtherFiles()
    {
        var fresh = new List<OtherFileVm>();
        MediaViewerSession? session = _folderSession;
        if (session is not null)
        {
            try
            {
                uint count = session.FolderFileCount;
                for (uint i = 0; i < count; ++i)
                {
                    MvFolderFile file = session.FolderFileAt(i);
                    fresh.Add(new OtherFileVm(session.FolderFileName(i), session.FolderFilePath(i),
                                              file.Size, file.MtimeUnix));
                }
            }
            catch (MediaViewerException ex)
            {
                // The listing moved under us (a relist cleared it): the next
                // FOLDER_READY reloads it.
                Debug.WriteLine(ex);
            }
        }
        // A relist that changed no file (a photo landed beside them) keeps the
        // rows, and the keyboard's place on one.
        if (fresh.SequenceEqual(OtherFiles)) return;
        OtherFiles.Clear();
        foreach (OtherFileVm vm in fresh) OtherFiles.Add(vm);
    }

    /// <summary>The header and rows, added under the photos by BuildGallery.</summary>
    private static void AddFilesSection(Panel stack)
    {
        ReleaseRepeater(ref _fileRepeater);
        _filesHeader = SectionLabel("");
        _filesHeader.Margin = Pad(0, 16, 0, 8);
        _fileRepeater = new ItemsRepeater
        {
            Layout = new StackLayout { Orientation = Orientation.Vertical, Spacing = 0 },
            ItemTemplate = new FileRowFactory(),
            Visibility = Visibility.Collapsed,
        };
        stack.Children.Add(_filesHeader);
        stack.Children.Add(_fileRepeater);
    }

    private static void ReleaseFilesSection()
    {
        ReleaseRepeater(ref _fileRepeater);
        _filesHeader = null;
    }

    /// <summary>True when the section shows (file search's filter hides it).</summary>
    private static bool UpdateFilesSection()
    {
        bool show = OtherFiles.Count > 0 && !_gsFiltering;
        if (_filesHeader is not null)
        {
            _filesHeader.Text = FolderWords.FilesHeader(OtherFiles.Count);
            _filesHeader.Visibility = show ? Visibility.Visible : Visibility.Collapsed;
        }
        if (_fileRepeater is not null)
        {
            // Bound once; the collection's own changes reach the rows. No
            // forced layout pass: this runs on every gallery update.
            if (show && !ReferenceEquals(_fileRepeater.ItemsSource, OtherFiles))
                _fileRepeater.ItemsSource = OtherFiles;
            _fileRepeater.Visibility = show ? Visibility.Visible : Visibility.Collapsed;
        }
        return show;
    }

    /// <summary>The keyboard onto Files row <paramref name="index"/>, or back to
    /// the canvas (native's gallery arrows, io::step_row over the date groups)
    /// for <see cref="OtherFilesKeys.BackToGrid"/>.</summary>
    private static void FocusFileRow(int index)
    {
        if (index == OtherFilesKeys.BackToGrid || _fileRepeater is null)
        {
            RestoreCanvasFocus();
            return;
        }
        if (_fileRepeater.GetOrCreateElement(index) is Control next)
        {
            next.StartBringIntoView();
            next.Focus(FocusState.Keyboard);
        }
    }

    // Off the UI thread: ShellExecute can wait on a slow share or a handler.
    private static void OpenOtherFile(string path) =>
        System.Threading.Tasks.Task.Run(() =>
        {
            try { Process.Start(new ProcessStartInfo(path) { UseShellExecute = true })?.Dispose(); }
            catch (Exception ex) { Debug.WriteLine(ex); }
        });

    private static void RevealInExplorer(string path) =>
        System.Threading.Tasks.Task.Run(() =>
        {
            try
            {
                Process.Start(new ProcessStartInfo("explorer.exe", $"/select,\"{path}\"") { UseShellExecute = false })?.Dispose();
            }
            catch (Exception ex) { Debug.WriteLine(ex); }
        });

    private static MenuFlyout FileContextMenuFor(OtherFileVm vm)
    {
        var menu = new MenuFlyout { MenuFlyoutPresenterStyle = MenuFlyoutPresenterStyle() };
        menu.Items.Add(Item("Open", "Enter", () => OpenOtherFile(vm.Path)));
        menu.Items.Add(Item("Show in Explorer", null, () => RevealInExplorer(vm.Path)));
        return menu;
    }

    private sealed class FileRowFactory : IElementFactory
    {
        public UIElement GetElement(ElementFactoryGetArgs args)
        {
            var vm = (OtherFileVm)args.Data;
            var icon = new FontIcon
            {
                Glyph = "",  // Page
                FontFamily = SymbolFont,
                FontSize = 14,
                Foreground = Brush(Body),
                VerticalAlignment = VerticalAlignment.Center,
            };
            TextBlock Cell(string text, SolidColorBrush brush, TextAlignment align) => new()
            {
                Text = text,
                FontFamily = UiFont,
                FontSize = 12,
                Foreground = brush,
                TextAlignment = align,
                TextTrimming = TextTrimming.CharacterEllipsis,
                VerticalAlignment = VerticalAlignment.Center,
            };
            var grid = new Grid { ColumnSpacing = Space(12), Padding = Pad(8, 0, 8, 0), MinHeight = 32 };
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(16) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(140) });
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(80) });
            TextBlock name = Cell(vm.Name, Brush(Title), TextAlignment.Left);
            TextBlock date = Cell(vm.ModifiedText, Brush(Body), TextAlignment.Left);
            TextBlock size = Cell(ByteSize.Text((long)Math.Min(vm.Size, (ulong)long.MaxValue)), Brush(Body),
                                  TextAlignment.Right);
            Grid.SetColumn(name, 1);
            Grid.SetColumn(date, 2);
            Grid.SetColumn(size, 3);
            grid.Children.Add(icon);
            grid.Children.Add(name);
            grid.Children.Add(date);
            grid.Children.Add(size);

            // A ContentControl, not a Button: a single click must not launch an
            // installer. It takes focus (Tab) and the system focus ring.
            var row = new ContentControl
            {
                Content = grid,
                IsTabStop = true,
                UseSystemFocusVisuals = true,
                HorizontalContentAlignment = HorizontalAlignment.Stretch,
                VerticalContentAlignment = VerticalAlignment.Stretch,
                Background = Brush(Microsoft.UI.Colors.Transparent),
                CornerRadius = Corner(4),
            };
            AutomationProperties.SetName(row, vm.Name);
            ToolTipService.SetToolTip(row, vm.Path);
            row.PointerEntered += (_, _) => row.Background = Brush(ChromeColour.Surface2);
            row.PointerExited += (_, _) => row.Background = Brush(Microsoft.UI.Colors.Transparent);
            row.DoubleTapped += (_, e) => { OpenOtherFile(vm.Path); e.Handled = true; };
            row.KeyDown += (_, e) =>
            {
                switch (e.Key)
                {
                    case Windows.System.VirtualKey.Enter:
                        OpenOtherFile(vm.Path);
                        e.Handled = true;
                        break;
                    // A row owns its arrows (OtherFilesKeys): they must not reach
                    // the gallery's Left / Right (the photo cursor) or scroll it.
                    case Windows.System.VirtualKey.Up:
                    case Windows.System.VirtualKey.Down:
                        FocusFileRow(OtherFilesKeys.Step(OtherFiles.IndexOf(vm),
                                                         e.Key == Windows.System.VirtualKey.Up ? -1 : 1,
                                                         OtherFiles.Count));
                        e.Handled = true;
                        break;
                    case Windows.System.VirtualKey.Left:
                    case Windows.System.VirtualKey.Right:
                        e.Handled = true;
                        break;
                }
            };
            row.ContextRequested += (_, e) =>
            {
                MenuFlyout menu = FileContextMenuFor(vm);
                if (e.TryGetPosition(row, out Windows.Foundation.Point at))
                    menu.ShowAt(row, new Microsoft.UI.Xaml.Controls.Primitives.FlyoutShowOptions { Position = at });
                else
                    menu.ShowAt(row);
                e.Handled = true;
            };
            return row;
        }

        public void RecycleElement(ElementFactoryRecycleArgs args) { }
    }
}

internal sealed record OtherFileVm(string Name, string Path, ulong Size, long MtimeUnix)
{
    public string ModifiedText => MtimeUnix <= 0 ? ""
        : DateTimeOffset.FromUnixTimeSeconds(MtimeUnix).LocalDateTime.ToString("g", System.Globalization.CultureInfo.CurrentCulture);
}
