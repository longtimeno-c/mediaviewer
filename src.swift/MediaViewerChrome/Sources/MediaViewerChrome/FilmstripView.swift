// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// PR 18's filmstrip (docs/design/10-roadmap.md, folded-in Windows PR 4, docs/design/12
// 2026-09-17): a bottom strip over the same folder_model/JPEG-512 cache the
// gallery uses. `T` toggles it (main_mac.mm's keyDown:, which also toggles
// input_snapshot.chrome_bottom_px so the canvas reclaims the space when
// hidden) -- this view only draws, it doesn't decide its own visibility.
import SwiftUI

struct FilmstripView: View {
  @ObservedObject private var store = FolderStore.shared

  var body: some View {
    ScrollViewReader { proxy in
      ScrollView(.horizontal, showsIndicators: false) {
        // LazyHStack, not HStack: PR 18's verify line asks for 2000 mixed
        // JPEGs to scroll "without a hitch" -- eagerly building 2000 cells
        // (and requesting 2000 thumbnails) up front is exactly the hitch.
        LazyHStack(spacing: 4) {  // the strip keeps its sizes under a theme (docs/ADDONS.md)
          ForEach(store.names.indices, id: \.self) { index in
            // A stale row of a list that just shrank (a search result replacing
            // the folder): skip it, never index past the end.
            if store.names.indices.contains(index) {
              FilmstripCell(
                index: index, name: store.names[index], highlight: store.highlight(at: index),
                isMarked: store.markedNames.contains(store.names[index]),
                isClip: store.isClip(at: index),
                isBlurred: store.isBlurred(at: index),
                thumbKey: store.thumbKey(at: index), slot: store.slot(at: index)
              )
              .id(index)
              .onTapGesture { store.select(index) }
              // docs/design/25, issue #402: the add-ons' context-menu entries, as on
              // the gallery's tile for the same file, then Share (TileMenu, #444).
              .onHover { inside in TileMenu.shared.hover(index, inside: inside, gallery: false) }
              .fileDrag { store.dragFiles(from: index) }
            }
          }
        }
        .padding(.horizontal, 8)
        .frame(height: 88)
      }
      .frame(maxWidth: .infinity, maxHeight: .infinity)
      // Keeps the current selection in view across arrow-key navigation, not
      // just mouse clicks inside the strip. A child observing only the
      // selection, so a step does not rebuild the strip (issue #179).
      .background { FollowSelection(proxy: proxy, anchor: .center) }
      .background(.regularMaterial)
    }
  }
}

private struct FilmstripCell: View {
  let index: Int
  let name: String
  // Observed per cell, like the slot: a step of the selection re-renders the
  // cell it left and the one it reached.
  @ObservedObject var highlight: CellHighlight
  let isMarked: Bool
  let isClip: Bool
  var isBlurred = false
  let thumbKey: String
  // Observed per cell: a thumbnail arriving re-renders this cell only.
  @ObservedObject var slot: ThumbSlot

  var body: some View {
    ZStack {
      if let image = slot.image {
        Image(decorative: image, scale: 1)
          .resizable()
          .aspectRatio(contentMode: .fit)
      } else {
        Rectangle().fill(.quaternary)
      }
    }
    .frame(width: 78, height: 78)
    .clipShape(RoundedRectangle(cornerRadius: MVTheme.radius(4)))
    .overlay(
      RoundedRectangle(cornerRadius: MVTheme.radius(4))
        .strokeBorder(highlight.isCurrent ? MVTheme.accent : .clear, lineWidth: 2)
    )
    .overlay {
          if isBlurred { SensitiveBadge(diameter: 28) } else if isClip { PlayBadge(diameter: 28) }
        }
    .overlay(alignment: .topTrailing) { if isMarked { MarkBadge() } }
    .onAppear { FolderStore.shared.thumbCellAppeared(key: thumbKey, at: index) }
    // Issue #835: another computer's tile not come yet is called off when its last cell goes.
    .onDisappear { FolderStore.shared.thumbCellDisappeared(key: thumbKey, at: index) }
    // Cells are identified by index: a new listing (a result list replacing
    // the folder, another folder with the same names) or a rewritten file
    // reuses them without a fresh onAppear, so ask again.
    .onChange(of: thumbKey) { old, new in
      FolderStore.shared.thumbCellDisappeared(key: old, at: index)
      FolderStore.shared.thumbCellAppeared(key: new, at: index)
    }
  }
}
