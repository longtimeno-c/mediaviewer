// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// §11.1 Back up this iPhone?: the setup step after the first copy, shown only when the server lets
// this phone back up and no folder is chosen yet. One choice, then the library. Change… opens the
// Backup screen's own chooser (a folder inside the backup folder, a New Folder, the layout). The
// "Back up when the app is open" switch is here too, as on the Backup screen; the rest stays there.
import MobileKit
import SwiftUI

struct BackupOfferScreen: View {
  @Environment(AppModel.self) private var model
  let folders: [BackupFolder]
  @State private var folder: BackupFolder?
  @State private var layout: BackupLayout = .yearMonth
  @State private var automatic = true
  @State private var choosing = false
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
        Text("Backs up to").font(.footnote.weight(.semibold)).foregroundStyle(Theme.title)
        Button {
          choosing = true
        } label: {
          HStack {
            Image(systemName: "folder").foregroundStyle(Theme.body)
            Text(folder?.label ?? "Choose").font(.subheadline).foregroundStyle(Theme.title).lineLimit(2)
            Spacer()
            Text("Change").font(.subheadline).foregroundStyle(Theme.accent)
          }
          .frame(minHeight: 44)
          .contentShape(Rectangle())
        }
        .buttonStyle(TileButtonStyle())
        .accessibilityIdentifier("backupOffer.change")
        Text(FailureCopy.backupOwnFolder)
          .font(.footnote).foregroundStyle(Theme.body)
          .fixedSize(horizontal: false, vertical: true)
        Text("\(layout.title): \(layout.example)")
          .font(.footnote).foregroundStyle(Theme.body)
          .fixedSize(horizontal: false, vertical: true)
        Text(FailureCopy.backupSkipped)
          .font(.footnote).foregroundStyle(Theme.body)
          .fixedSize(horizontal: false, vertical: true)
      }
      .padding(.top, 32)
      Toggle(isOn: $automatic) {
        VStack(alignment: .leading, spacing: 2) {
          Text("Back up when the app is open").font(.subheadline).foregroundStyle(Theme.title)
          Text("On Wi-Fi only, newest photos first.")
            .font(.footnote).foregroundStyle(Theme.body)
            .fixedSize(horizontal: false, vertical: true)
        }
      }
      .tint(Theme.accent)
      .disabled(working)
      .accessibilityIdentifier("backupOffer.automatic")
      .padding(.top, 24)
    } footer: {
      VStack(spacing: 8) {
        Button("Back up this iPhone") {
          guard let folder else { return }
          working = true
          Task { await model.turnOnBackup(to: folder, layout: layout, automatic: automatic) }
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
    .sheet(isPresented: $choosing) {
      FolderChoice(folders: folders, failure: nil, sample: sample, current: folder, layout: layout,
                   askAgain: nil) { picked, pickedLayout in
        folder = picked
        layout = pickedLayout
      }
      .environment(model)
      .presentationDetents([.medium, .large])
    }
  }
}
