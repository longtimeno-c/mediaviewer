// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// §11.1 Back up this iPhone?: the setup step after the first copy, shown only when the server lets
// this phone back up and no folder is chosen yet. One choice, then the library. Everything else
// (the layout, the switches, what is left) stays on the Backup screen in Settings.
import MobileKit
import SwiftUI

struct BackupOfferScreen: View {
  @Environment(AppModel.self) private var model
  let folders: [BackupFolder]
  @State private var folder: BackupFolder?
  @State private var subfolder = ""
  @State private var working = false

  var body: some View {
    let sample = model.connection.isSample
    SetupPage {
      Text("Back up this iPhone?")
        .font(.largeTitle.bold())
        .foregroundStyle(Theme.title)
        .padding(.top, 32)
      Text(sample ? FailureCopy.backupSampleAbout : FailureCopy.backupOfferAbout)
        .font(.body)
        .foregroundStyle(Theme.body)
        .fixedSize(horizontal: false, vertical: true)
        .padding(.top, 12)
      VStack(alignment: .leading, spacing: 8) {
        Text(folders.count > 1 ? "Back up to" : "Backs up to")
          .font(.footnote.weight(.semibold)).foregroundStyle(Theme.title)
        ForEach(folders) { f in
          Button {
            folder = f
          } label: {
            HStack {
              if folders.count > 1 {
                Image(systemName: folder?.id == f.id ? "checkmark.circle.fill" : "circle")
                  .foregroundStyle(folder?.id == f.id ? Theme.accent : Theme.body)
              } else {
                Image(systemName: "folder").foregroundStyle(Theme.body)
              }
              Text(f.label).font(.subheadline).foregroundStyle(Theme.title)
              Spacer()
            }
            .frame(minHeight: 44)
            .contentShape(Rectangle())
          }
          .buttonStyle(TileButtonStyle())
          .disabled(folders.count == 1)
          .accessibilityIdentifier("backupOffer.folder.\(f.label)")
        }
        if let folder {
          SubfolderChoice(folder: folder, subfolder: $subfolder)
            .padding(.top, 8)
            .onChange(of: folder.id) { _, _ in subfolder = "" }
        }
        Text("Filed by year and month, as \(example).")
          .font(.footnote).foregroundStyle(Theme.body)
          .fixedSize(horizontal: false, vertical: true)
        Text(FailureCopy.backupSkipped)
          .font(.footnote).foregroundStyle(Theme.body)
          .fixedSize(horizontal: false, vertical: true)
      }
      .padding(.top, 32)
    } footer: {
      VStack(spacing: 8) {
        Button("Back up this iPhone") {
          guard let folder else { return }
          working = true
          Task { await model.turnOnBackup(to: folder, subfolder: subfolder) }
        }
        .buttonStyle(PrimaryButtonStyle())
        .disabled(folder == nil || working)
        .accessibilityIdentifier("backupOffer.turnOn")
        Button("Not now") { model.leaveBackupOffer() }
          .buttonStyle(SecondaryButtonStyle())
          .disabled(working)
          .accessibilityIdentifier("backupOffer.notNow")
        Text(FailureCopy.backupOfferLater)
          .font(.footnote).foregroundStyle(Theme.body)
          .multilineTextAlignment(.center)
      }
    }
    .onAppear { if folder == nil { folder = folders.first } }
  }

  private var example: String {
    subfolder.isEmpty ? BackupLayout.yearMonth.example : "\(subfolder)/\(BackupLayout.yearMonth.example)"
  }
}
