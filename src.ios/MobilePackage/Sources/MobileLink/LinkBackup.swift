// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Phone backup, release 1.1 (docs/plans/mobile.md §10b): Photos, newest first, to the backup
// folder on the NAS while the app is open, through src/mobile/backup.* (mv_backup_* in
// mv_mobile_link.h). One original at a time is exported from PhotoKit to a scratch file, downloaded
// from iCloud first if need be, sent and removed, so the phone never holds more than the largest
// file. With the sample library the server is "Sample server on this iPhone", a folder in the app's own
// storage: nothing is sent anywhere, and Forget removes it.
// A run the person started goes on after they leave the app on iOS 26, as a
// BGContinuedProcessingTask with the system's progress on the Lock Screen and in the Dynamic
// Island; an automatic run gets the short time iOS gives an app that was just left, unless the
// person asks for it to keep going (Apple's rule: that time is for work the person started).
import AVFoundation
import BackgroundTasks
import CMobileLink
import CoreLocation
import Foundation
import ImageIO
import MobileKit
import MobileLinkSupport
import Network
import Photos
import UIKit

/// One open `mv_backup`, closed when the last user lets go: a run, a folder listing and Forget can
/// each hold it, and none closes it under another. It holds its link, released only after the close.
final class BackupHandle: @unchecked Sendable {
  let raw: OpaquePointer
  let link: LinkHandle
  let library: String
  init(raw: OpaquePointer, link: LinkHandle, library: String) {
    self.raw = raw
    self.link = link
    self.library = library
  }
  deinit { mv_backup_close(raw) }  // stored properties (the link) go after this body
}

/// Registered in Info.plist's BGTaskSchedulerPermittedIdentifiers.
private let backupTaskIdentifier = "io.github.longtimeno-c.mediaviewer.mobile.backup"

public final class LinkBackup: BackupService, @unchecked Sendable {
  private let connection: LinkConnection
  private let lock = NSLock()
  private var snapshot: BackupSnapshot
  private var listeners: [UUID: AsyncStream<BackupSnapshot>.Continuation] = [:]
  private var handle: BackupHandle?
  private var opening: Task<BackupHandle?, Never>?  // single-flight open
  private var running = false
  private var cancel: LinkCancel?            // made with the run, so a stop before it starts still counts
  private enum StopReason { case none, offWiFi, other }
  private var stopReason = StopReason.none
  private var restartPending = false         // a folder chosen while a run was stopping
  // Stopped by the person (Stop): nothing starts by itself again (opening the app, Wi-Fi coming
  // back) until they start it, choose a folder, or the app is launched afresh (owner, 2026-11-29:
  // "no way of turning off backup properly").
  private var heldByPerson = false
  private var runAllowsNetwork = false       // iCloud downloads only on Wi-Fi, or when asked
  private var localIDs: [String: String] = [:]  // ledger key -> Photos local identifier, from the last listing
  private var onWiFi = false
  /// Time to go on after the app is left, while a run is under way (main thread only).
  private var backgroundTask = UIBackgroundTaskIdentifier.invalid
  private let continued = ContinuedCopy()  // the BGContinuedProcessingTask's bookkeeping (iOS 26)
  private var continuedLine = ""            // the subtitle last shown in the system's progress
  private let listingCache = BackupListingCache(file: LinkBackup.root.appendingPathComponent("listing.json"))
  private let monitor = NWPathMonitor()
  // Concurrent: a run blocks one thread for as long as it lasts, while the screen still asks for folders.
  private let queue = DispatchQueue(label: "mediaviewer.backup", qos: .utility, attributes: .concurrent)
  private let defaults = UserDefaults.standard
  /// This run's copied and trashed counts, as the core last said (under `lock`).
  private var runCounts = RunCounts()
  /// The run's counts for its last-run line, as the core last said them.
  private struct RunCounts {
    var copied = 0, trashed = 0, byOther = 0, elsewhere = 0, undated = 0
    var others: [String] = []
  }

  private enum Key {
    static let folderID = "backup.folderID", folderLabel = "backup.folderLabel", layout = "backup.layout"
    static let automatic = "backup.automatic", allowsSleep = "backup.allowsSleep", library = "backup.library"
    static let lastRun = "backup.lastRun"
  }

  /// Application Support, excluded from iCloud backup (§8.3): the ledger and the sample "NAS".
  static let root = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
    .appendingPathComponent("backup", isDirectory: true)
  static var ledger: URL { root.appendingPathComponent("ledger.db") }
  static var sampleNAS: URL { root.appendingPathComponent("sample-nas", isDirectory: true) }
  static let scratch = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask)[0]
    .appendingPathComponent("backup-scratch", isDirectory: true)

  public init(connection: LinkConnection) {
    self.connection = connection
    var s = BackupSnapshot()
    s.layout = BackupLayout(rawValue: defaults.integer(forKey: Key.layout)) ?? .yearMonth
    s.automatic = defaults.object(forKey: Key.automatic) as? Bool ?? true
    s.allowsSleep = defaults.bool(forKey: Key.allowsSleep)
    // A folder belongs to the library it was chosen for.
    if defaults.string(forKey: Key.library) == LinkConnection.storedLibraryID,
       let id = defaults.string(forKey: Key.folderID), let label = defaults.string(forKey: Key.folderLabel) {
      s.folder = BackupFolder(id: id, label: label, writable: true)
    }
    s.isSample = connection.current.isSample
    if let data = defaults.data(forKey: Key.lastRun) { s.lastRun = try? JSONDecoder().decode(BackupLastRun.self, from: data) }
    snapshot = s
    connection.setBeforeRemoval { [weak self] in await self?.removeForForget() }
    monitor.pathUpdateHandler = { [weak self] path in self?.pathChanged(path) }
    monitor.start(queue: DispatchQueue(label: "mediaviewer.backup.path"))
    let center = NotificationCenter.default
    center.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main) { [weak self] _ in
      MainActor.assumeIsolated { self?.endBackgroundTime() }
      self?.startIfAutomatic()  // a run that went on while the app was away is still running: nothing to start
    }
    // Leaving the app for a moment (a message, the camera) does not stop the run: it goes on for
    // the time iOS gives an app that was just left, and stops only when that runs out. The backup
    // still runs only while the app is in use (§10b); the service keeps an unfinished file to go on from.
    center.addObserver(forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: .main) { [weak self] _ in
      MainActor.assumeIsolated { self?.beginBackgroundTime() }
    }
    Task.detached { [weak self] in
      guard let self else { return }
      for await snap in connection.updates() {
        self.change { $0.isSample = snap.isSample }
        if !snap.hasLibrary { self.stop(because: .other) }
      }
    }
  }

  deinit { monitor.cancel() }

  // MARK: BackupService

  public var current: BackupSnapshot { lock.withLock { snapshot } }

  public func updates() -> AsyncStream<BackupSnapshot> {
    AsyncStream { continuation in
      let id = UUID()
      lock.withLock { listeners[id] = continuation }
      // Behind the sends already queued, so an older one never lands after this.
      publishQueue.async { [weak self] in self.map { continuation.yield($0.current) } }
      continuation.onTermination = { [weak self] _ in
        guard let self else { return }
        self.lock.withLock { self.listeners[id] = nil }
      }
    }
  }

  public func folders() async throws -> [BackupFolder] {
    guard let h = await openHandle() else { throw BackupState.unreachable }
    return try await onQueue {
      final class Box { var list: [BackupFolder] = [] }
      let box = Box()
      let status = mv_backup_folders(h.raw, { ctx, id, label, writable in
        guard let ctx, let id, let label else { return }
        Unmanaged<Box>.fromOpaque(ctx).takeUnretainedValue().list.append(
          BackupFolder(id: String(cString: id), label: String(cString: label), writable: writable != 0))
      }, Unmanaged.passUnretained(box).toOpaque())
      switch status {
      case Int32(MV_LINK_OK.rawValue): return box.list
      case Int32(MV_LINK_TOO_OLD.rawValue): throw BackupState.serviceTooOld
      // None because this phone is limited to other folders (mv_backup_folders).
      case Int32(MV_LINK_NO_FOLDER.rawValue): throw BackupState.folderNotAllowed
      default: throw BackupState.unreachable
      }
    }
  }

  public func subfolders(of folder: BackupFolder) async throws -> [BackupFolder] {
    guard let h = await openHandle() else { throw BackupState.unreachable }
    return try await onQueue {
      final class Box { var names: [String] = [] }
      let box = Box()
      let status = folder.id.withCString { id in
        mv_backup_subfolders(h.raw, id, { ctx, name in
          guard let ctx, let name else { return }
          Unmanaged<Box>.fromOpaque(ctx).takeUnretainedValue().names.append(String(cString: name))
        }, Unmanaged.passUnretained(box).toOpaque())
      }
      switch status {
      case Int32(MV_LINK_OK.rawValue): return box.names.compactMap { folder.child(named: $0) }
      case Int32(MV_LINK_NOT_FOUND.rawValue): return []  // chosen but not made yet: the first backup makes it
      case Int32(MV_LINK_DENIED.rawValue): throw BackupState.folderNotAllowed
      default: throw BackupState.unreachable
      }
    }
  }

  public func makeFolder(named name: String, in folder: BackupFolder) async throws -> BackupFolder {
    guard let child = folder.child(named: name) else { throw BackupFolderRefused() }
    guard let h = await openHandle() else { throw BackupState.unreachable }
    return try await onQueue {
      let status = folder.id.withCString { id in
        child.name.withCString { n in mv_backup_make_folder(h.raw, id, n, { _, _ in }, nil) }
      }
      switch status {
      case Int32(MV_LINK_OK.rawValue): return child
      case Int32(MV_LINK_INVALID.rawValue): throw BackupFolderRefused()
      case Int32(MV_LINK_DENIED.rawValue): throw BackupState.folderNotAllowed
      default: throw BackupState.unreachable
      }
    }
  }

  public func requestPhotosAccess() async -> Bool {
    let status = await PHPhotoLibrary.requestAuthorization(for: .readWrite)
    change { $0.limitedAccess = status == .limited }
    return status == .authorized || status == .limited
  }

  public func choose(folder: BackupFolder, layout: BackupLayout) async {
    let wasRunning = lock.withLock { () -> Bool in
      heldByPerson = false  // choosing a folder is starting it
      if running { restartPending = true }
      return running
    }
    if wasRunning { stop(because: .other) }
    defaults.set(folder.id, forKey: Key.folderID)
    defaults.set(folder.label, forKey: Key.folderLabel)
    defaults.set(layout.rawValue, forKey: Key.layout)
    defaults.set(connection.libraryID, forKey: Key.library)
    change {
      $0.folder = folder
      $0.layout = layout
      $0.state = .off
      $0.backedUp = 0
      $0.total = 0
    }
    if !wasRunning { begin(overMobileData: false, personAsked: true) }  // else the stopping run starts the next one
  }

  public func setAutomatic(_ on: Bool) {
    defaults.set(on, forKey: Key.automatic)
    change { $0.automatic = on }
    if on {
      lock.withLock { heldByPerson = false }
      startIfAutomatic()
    } else {
      stop(because: .other)  // off means off: the run going now stops too
    }
  }

  public func setAllowsSleep(_ on: Bool) {
    defaults.set(on, forKey: Key.allowsSleep)
    change { $0.allowsSleep = on }
    updateIdleTimer()
  }

  /// The person's own start (Back up now, a folder chosen): it goes on after they leave the app.
  public func start(overMobileData: Bool) {
    lock.withLock { heldByPerson = false }
    begin(overMobileData: overMobileData, personAsked: true)
  }

  private func begin(overMobileData: Bool, personAsked: Bool) {
    // The system's continued task can only be asked for on the main thread. A folder chosen (the
    // backup offer, Backup's folder list) starts from elsewhere, and that run used to stop shortly
    // after the app was left.
    guard !personAsked || Thread.isMainThread else {
      DispatchQueue.main.async { self.begin(overMobileData: overMobileData, personAsked: personAsked) }
      return
    }
    let cancel: LinkCancel? = lock.withLock {
      guard !running, snapshot.folder != nil else { return nil }
      running = true
      stopReason = .none
      let c = LinkCancel()
      self.cancel = c
      return c
    }
    guard let cancel else { return }
    // Asked before the run starts, so the run's end always finds it live and completes it.
    let continues = personAsked && submitContinuedTask()
    change { $0.afterLeaving = continues ? .continues : (Self.canContinue ? .canContinue : .stops) }
    Task.detached(priority: .utility) { [weak self] in
      guard let self else { return }
      await self.run(overMobileData: overMobileData, cancel: cancel)
      self.continued.finished(success: self.current.state == .done)
      let again = self.lock.withLock { () -> Bool in
        self.running = false
        self.cancel = nil
        let again = self.restartPending
        self.restartPending = false
        return again
      }
      self.change { $0.afterLeaving = .stops }
      self.updateIdleTimer()
      await MainActor.run {
        if again {
          self.begin(overMobileData: false, personAsked: true)  // a folder the person chose
        } else {
          self.endBackgroundTime()
        }
      }
    }
  }

  public func keepGoingAfterLeaving() {
    guard lock.withLock({ running }), !continued.isLive, submitContinuedTask() else { return }
    change { $0.afterLeaving = .continues }
  }

  // MARK: Continued processing (iOS 26)

  /// Must run before the app finishes launching (Apple's rule for task registration).
  public static func registerBackgroundWork() {
    #if os(iOS)  // BGContinuedProcessingTask is iPhone and iPad only (the Apple TV app, docs/plans/apple-tv.md)
    guard #available(iOS 26.0, *) else { return }
    _ = BGTaskScheduler.shared.register(forTaskWithIdentifier: backupTaskIdentifier, using: nil) { task in
      guard let task = task as? BGContinuedProcessingTask, let me = LinkBackup.shared else {
        task.setTaskCompleted(success: false)
        return
      }
      me.adopt(task)
    }
    #endif
  }

  /// The service the app runs with; the background handler reaches it through this.
  public nonisolated(unsafe) static weak var shared: LinkBackup?
  public func becomeShared() { LinkBackup.shared = self }

  private static var canContinue: Bool {
    if #available(iOS 26.0, *) { return true }
    return false
  }

  /// Asks the system to keep the run going after the app is left. Only on the main thread while the
  /// app is in front (the person's action is what the system allows it for): false when refused,
  /// or not then. So every person-started `begin` is called on the main thread.
  private func submitContinuedTask() -> Bool {
    #if !os(iOS)
    return false  // the Apple TV has no continued tasks
    #else
    guard #available(iOS 26.0, *), Thread.isMainThread,
          MainActor.assumeIsolated({ UIApplication.shared.applicationState == .active }) else { return false }
    let request = BGContinuedProcessingTaskRequest(identifier: backupTaskIdentifier, title: "Backing up photos",
                                                   subtitle: "MediaViewer is copying your photos to your server.")
    request.strategy = .fail
    lock.withLock { continuedLine = "" }
    // Refused (the Simulator, or one already running): the run still goes on while the app is open.
    return continued.submit { try BGTaskScheduler.shared.submit(request) }
    #endif
  }

  #if os(iOS)
  @available(iOS 26.0, *)
  private func adopt(_ task: BGContinuedProcessingTask) {
    task.expirationHandler = { [weak self] in
      guard let self else { return }
      // The system took the time back, or the person stopped it from its progress view: the run
      // stops between two files, and its end completes the task (Apple's rule, even when expired).
      self.continued.expire()
      self.stop(because: .other)
    }
    continued.adopt(BackupContinuedTask(task))
    publishQueue.async { [weak self] in self.map { $0.reportContinued($0.current) } }  // in order with the sends
  }
  #endif

  /// The system's progress: Photos looked through while listing, then files backed up, as one
  /// bar that only goes forward. It moves within a file too (a long video is still progress to the
  /// system, which may end a task that seems stuck), and it is full only when the run ends.
  private func reportContinued(_ s: BackupSnapshot) {
    guard continued.isHeld else { return }
    let line: String
    let done: Double
    if let listing = s.listing {
      done = Self.listingShare * listing.fraction
      line = listing.line
    } else if s.total > 0 {
      let copied = min(1, (Double(s.backedUp) + s.currentFraction) / Double(s.total))
      done = Self.listingShare + (1 - Self.listingShare) * copied
      line = s.line
    } else {
      return
    }
    let units = Self.progressUnits
    continued.progress(done: min(units - 1, Int64(done * Double(units))), total: units)
    let changed = lock.withLock { () -> Bool in
      defer { continuedLine = line }
      return continuedLine != line
    }
    if changed { continued.describe(line) }
  }

  /// The system's bar: the first tenth for the listing, the rest for the copying.
  private static let listingShare = 0.1
  private static let progressUnits: Int64 = 10_000

  @MainActor private func beginBackgroundTime() {
    // The system's continued task, if it has one, keeps the run going on its own.
    guard lock.withLock({ running }), backgroundTask == .invalid, !continued.isHeld else { return }
    backgroundTask = UIApplication.shared.beginBackgroundTask(withName: "Backing up photos") { [weak self] in
      // Out of time: stop between two files (or two listing batches), as leaving the app used to.
      MainActor.assumeIsolated {
        guard let self else { return }
        if !self.continued.isHeld { self.stop(because: .other) }  // handed over meanwhile: that task carries it
        self.endBackgroundTime()
      }
    }
    if backgroundTask == .invalid && !continued.isHeld { stop(because: .other) }  // none given
  }

  @MainActor private func endBackgroundTime() {
    guard backgroundTask != .invalid else { return }
    UIApplication.shared.endBackgroundTask(backgroundTask)
    backgroundTask = .invalid
  }

  /// The person's Stop: this run stops, and none starts by itself until they start one. The
  /// system taking its time back is no Stop (stop(because:)): the next opening starts it again.
  public func stop() {
    lock.withLock { heldByPerson = true }
    stop(because: .other)
  }

  private func stop(because reason: StopReason) {
    let c: LinkCancel? = lock.withLock {
      if running && stopReason == .none { stopReason = reason }
      return cancel
    }
    c?.fire()
  }

  public func notBackedUp() async -> [String] {
    guard let h = lock.withLock({ handle }) else { return [] }
    let map = lock.withLock { localIDs }
    return await onQueue {
      final class Box { var keys: [String] = [] }
      let box = Box()
      _ = mv_backup_remaining(h.raw, { ctx, key in
        guard let ctx, let key else { return }
        Unmanaged<Box>.fromOpaque(ctx).takeUnretainedValue().keys.append(String(cString: key))
      }, Unmanaged.passUnretained(box).toOpaque())
      return box.keys.compactMap { map[$0] }
    }
  }

  public func thumbnail(ofPhoto id: String, side: CGFloat) async -> UIImage? {
    guard let asset = PHAsset.fetchAssets(withLocalIdentifiers: [id], options: nil).firstObject else { return nil }
    let options = PHImageRequestOptions()
    options.deliveryMode = .opportunistic
    options.isNetworkAccessAllowed = false
    options.resizeMode = .fast
    let scale = await MainActor.run { UIScreen.main.scale }
    return await withCheckedContinuation { c in
      var resumed = false
      PHImageManager.default().requestImage(for: asset, targetSize: CGSize(width: side * scale, height: side * scale),
                                            contentMode: .aspectFill, options: options) { image, info in
        let degraded = (info?[PHImageResultIsDegradedKey] as? Bool) ?? false
        guard !degraded, !resumed else { return }
        resumed = true
        c.resume(returning: image)
      }
    }
  }

  // MARK: The run

  private func startIfAutomatic() {
    let (automatic, folder, held) = lock.withLock { (snapshot.automatic, snapshot.folder, heldByPerson) }
    guard automatic, folder != nil, !held else { return }
    begin(overMobileData: false, personAsked: false)
  }

  private func run(overMobileData: Bool, cancel: LinkCancel) async {
    guard let folder = current.folder else { return }
    let sample = connection.current.isSample
    let wifi = lock.withLock { onWiFi }
    // Never over mobile data unless asked (§10b). The sample's "NAS" is on this phone, but an iCloud
    // original still downloads, so that too waits for Wi-Fi unless asked.
    lock.withLock { runAllowsNetwork = wifi || overMobileData }
    if !sample && !overMobileData && !wifi {
      change { $0.state = .pausedOffWiFi }
      return
    }
    let status = PHPhotoLibrary.authorizationStatus(for: .readWrite)
    var allowed = status == .authorized || status == .limited
    if status == .notDetermined { allowed = await requestPhotosAccess() }
    guard allowed else {
      change { $0.state = .noPhotosAccess }
      return
    }
    change {
      $0.limitedAccess = PHPhotoLibrary.authorizationStatus(for: .readWrite) == .limited
      $0.state = .checking
      $0.failures = []
    }
    lock.withLock { runCounts = RunCounts() }
    guard let h = await openHandle() else {
      change { $0.state = .unreachable }
      return
    }
    if mv_backup_cancelled(cancel.raw) != 0 { finishStopped(); return }
    updateIdleTimer()
    let layout = current.layout
    let b = h.raw
    let final: Int32 = await onQueue { [self] in
      // A stop while listing leaves the deletions as they were: they are read against a whole listing.
      guard let total = listPhotos(into: b, cancel: cancel.raw) else { return 0 }
      noteDeletions(into: b)
      if mv_backup_cancelled(cancel.raw) != 0 { return 0 }
      change {
        $0.total = total
        $0.listing = nil
      }
      let ctx = Unmanaged.passUnretained(self).toOpaque()
      var state: Int32 = 8  // unreachable, unless the run says otherwise
      let status = folder.id.withCString { id in
        mv_backup_run(b, id, Int32(layout.rawValue), cancel.raw, { ctx, localID, index, path, cancel, ymd in
          guard let ctx, let localID, let path else { return Int32(MV_LINK_INVALID.rawValue) }
          let me = Unmanaged<LinkBackup>.fromOpaque(ctx).takeUnretainedValue()
          return me.export(localID: String(cString: localID), index: Int(index), to: String(cString: path), cancel: cancel, ymd: ymd)
        }, { ctx, status in
          guard let ctx, let status else { return }
          Unmanaged<LinkBackup>.fromOpaque(ctx).takeUnretainedValue().report(status.pointee)
        }, ctx, &state)
      }
      return status == Int32(MV_LINK_OK.rawValue) ? state : 8
    }
    withExtendedLifetime(h) {}
    _ = await onQueue { [self] in
      deletionsHandled(by: b)
      return 0
    }
    var failures: [BackupFailureRow] = []
    _ = await onQueue {
      final class Box { var rows: [BackupFailureRow] = [] }
      let box = Box()
      mv_backup_failures(b, { ctx, key, name, why in
        guard let ctx, let key, let name, let why else { return }
        let reason: String
        switch String(cString: why) {
        case "gone": reason = "No longer in Photos"
        case "export": reason = "Couldn't be read from Photos"
        case "hash": reason = "Arrived damaged twice"
        default: reason = "Couldn't be copied"
        }
        Unmanaged<Box>.fromOpaque(ctx).takeUnretainedValue().rows.append(
          BackupFailureRow(id: String(cString: key) + "/" + String(cString: name), name: String(cString: name), reason: reason))
      }, Unmanaged.passUnretained(box).toOpaque())
      failures = box.rows
      return 0
    }
    let space = await onQueue { () -> BackupSpace? in
      var s = mv_backup_space()
      guard folder.id.withCString({ mv_backup_space_of(b, $0, &s) }) == Int32(MV_LINK_OK.rawValue) else { return nil }
      return BackupSpace(limitBytes: Int64(s.limit), usedBytes: Int64(s.used), roomBytes: Int64(s.room))
    }
    if final == 0 {  // idle: it was stopped
      finishStopped()
    } else {
      change { $0.state = Self.state(final) }
    }
    change {
      $0.currentName = nil
      $0.listing = nil
      $0.failures = failures
      $0.retrying = 0
      $0.retried = 0
      if let space { $0.space = space }
    }
    // A run that went to its end is the last run, kept across launches (as the desktop's is).
    if final == 3 || final == 12 {
      let last = lock.withLock { runCounts }
      let run = BackupLastRun(finished: Date(), copied: last.copied, failed: failures.count, trashed: last.trashed,
                              byOther: last.byOther, elsewhere: last.elsewhere, others: last.others, undated: last.undated)
      if let data = try? JSONEncoder().encode(run) { defaults.set(data, forKey: Key.lastRun) }
      change { $0.lastRun = run }
    }
    withExtendedLifetime(h) {}
  }

  /// A stopped run says why: off Wi-Fi keeps §11.1's paused state and its mobile-data button.
  private func finishStopped() {
    let reason = lock.withLock { stopReason }
    change {
      $0.currentName = nil
      $0.listing = nil
      $0.state = reason == .offWiFi ? .pausedOffWiFi : .off
    }
  }

  /// The person's Photos, newest first, as the core's items. Returns how many; nil when stopped.
  /// A big library takes a while (each photo's originals are asked of Photos), so it goes in
  /// batches: the screen counts them, and a stop or leaving the app ends it between two.
  private func listPhotos(into b: OpaquePointer, cancel: OpaquePointer) -> Int? {
    mv_backup_clear_items(b)
    let options = PHFetchOptions()
    options.sortDescriptors = [NSSortDescriptor(key: "creationDate", ascending: false)]
    options.includeAssetSourceTypes = [.typeUserLibrary]
    // Owner's call B8 (2026-11-12): no hidden photos, and of a burst only the photo Photos shows.
    options.includeHiddenAssets = false
    options.includeAllBurstAssets = false
    let assets = PHAsset.fetchAssets(with: options)
    let count = assets.count
    change { $0.listing = BackupListing(looked: 0, of: count) }
    // What earlier listings learnt (listing.json), so only new and changed photos are asked about;
    // then the last listing's keys (deletions.json), from before that file. An iCloud id never changes.
    let cache = listingCache
    cache.load()
    var known = Self.loadDeletions().keys
    known.merge(cache.keys) { old, cached in cached.hasPrefix(BackupKeys.localPrefix) ? old : cached }
    var keys: [String: String] = [:]
    var seen = Set<String>()
    seen.reserveCapacity(count)
    var added = 0
    let calendar = Calendar.current
    let batch = 500
    var at = 0
    while at < count {
      if mv_backup_cancelled(cancel) != 0 {
        cache.save()  // leaving part way keeps what was learnt
        return nil
      }
      let range = at..<min(count, at + batch)
      // PhotoKit's objects for a batch go with it, not at the end of the whole listing.
      autoreleasepool {
        let chunk = assets.objects(at: IndexSet(integersIn: range))
        // §10b: PHCloudIdentifier where iCloud Photos gives one, since a local id is per device.
        let cloud = BackupKeys.keys(for: chunk.map(\.localIdentifier), known: known) { ids in
          var found: [String: String] = [:]
          for (local, result) in PHPhotoLibrary.shared().cloudIdentifierMappings(forLocalIdentifiers: ids) {
            if case .success(let id) = result { found[local] = id.stringValue }
          }
          return found
        }
        for asset in chunk {
          let local = asset.localIdentifier
          seen.insert(local)
          guard let key = cloud[local] else { continue }
          let stamp = asset.modificationDate?.timeIntervalSince1970
          let json: String
          if let cached = cache.entry(for: local, stamp: stamp) {
            json = cached.resources
          } else {
            // Asking Photos for an asset's resources is the slow part of a listing.
            let resources = Self.originals(of: asset)
            guard !resources.isEmpty else { continue }
            json = "[" + resources.map { "{\"kind\":\"\($0.kind)\",\"name\":\(Self.jsonString($0.name))}" }.joined(separator: ",") + "]"
          }
          if let stamp { cache.set(BackupListingEntry(stamp: stamp, key: key, resources: json), for: local) }
          let date = calendar.dateComponents([.year, .month, .day], from: asset.creationDate ?? Date())
          // The moment it was taken: the time its files carry on the server, so a file manager
          // there dates them by it and not by the day of the backup. Int64.min: Photos has none.
          let taken = asset.creationDate.map { Int64($0.timeIntervalSince1970.rounded(.down)) } ?? Int64.min
          let status = key.withCString { k in
            asset.localIdentifier.withCString { l in
              json.withCString { j in mv_backup_add_item(b, k, l, Int32(date.year ?? 1970), Int32(date.month ?? 1), Int32(date.day ?? 1), taken, j) }
            }
          }
          if status == Int32(MV_LINK_OK.rawValue) {
            keys[key] = asset.localIdentifier
            added += 1
          }
        }
      }
      at = range.upperBound
      cache.saveIfDue()
      change { $0.listing = BackupListing(looked: at, of: count) }
    }
    cache.keepOnly(seen)
    cache.save()
    lock.withLock { localIDs = keys }
    return added
  }

  // MARK: Photos deleted on this phone

  /// Photos deleted on this phone, from Photos' own change history (never a photo merely missing
  /// from the listing: hidden ones and a burst's other frames are left out of it). Their keys wait
  /// here until a run has moved their copies into the trash of the server's backup folder.
  struct Deletions: Codable {
    var token: Data?
    var pending: [String] = []
    var keys: [String: String] = [:]  // Photos local identifier -> ledger key, as of the last listing
    /// #832 S7: Clear out's journal, the Photos local identifiers the person binned there, written
    /// before Photos deletes them. Their backup copies go to the trash however many there are.
    var deliberate: [String]?
    /// Of `deliberate`, those Photos was seen to delete for Clear out (the app lived through the
    /// prompt). Only these become deliberate keys: one journalled then deleted some other way (the
    /// app killed at the prompt, then the photo removed elsewhere) stays under the bulk guard.
    var confirmed: [String]?
    /// The ledger key of each journal entry, from the first listing that named it: a later run's
    /// listing no longer does once Photos has deleted it.
    var journalKeys: [String: String]?
    /// Gone from Photos but not yet confirmed at the last run: the confirm may land just after a
    /// run reads the journal, so an entry gets one more run before it is dropped.
    var unconfirmedGone: [String]?
    /// The ledger keys of those, once a run has read them: what the core is told is deliberate.
    var deliberateKeys: [String]?
  }
  /// One read-modify-write of `deletions.json` at a time: the run and Clear out both write it.
  static let deletionsLock = NSLock()

  /// #832 S7: Clear out notes the photos it is about to delete (`withdraw` false), and takes back
  /// the ones Photos did not delete (the person declined, or it failed). false: not written, and
  /// Clear out must not delete them.
  public static func journalDeliberate(_ localIDs: [String], withdraw: Bool) -> Bool {
    deletionsLock.withLock {
      var d = loadDeletions()
      var set = Set(d.deliberate ?? [])
      if withdraw { set.subtract(localIDs) } else { set.formUnion(localIDs) }
      d.deliberate = set.sorted()
      if withdraw, let confirmed = d.confirmed { d.confirmed = confirmed.filter { !localIDs.contains($0) } }
      return save(d)
    }
  }

  /// #832 S7: Photos deleted these for Clear out: the journal's entries for them now count.
  public static func confirmDeliberate(_ localIDs: [String]) {
    guard !localIDs.isEmpty else { return }
    deletionsLock.withLock {
      var d = loadDeletions()
      d.confirmed = Array(Set(d.confirmed ?? []).union(localIDs)).sorted()
      save(d)
    }
  }
  static var deletionsFile: URL { root.appendingPathComponent("deletions.json") }

  static func loadDeletions() -> Deletions {
    (try? Data(contentsOf: deletionsFile)).flatMap { try? JSONDecoder().decode(Deletions.self, from: $0) } ?? Deletions()
  }

  @discardableResult
  static func save(_ d: Deletions) -> Bool {
    guard let data = try? JSONEncoder().encode(d) else { return false }
    try? FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
    return (try? data.write(to: deletionsFile, options: [.atomic, .completeFileProtectionUntilFirstUserAuthentication])) != nil
  }

  /// Reads what Photos deleted since the last run and hands the core every key still waiting.
  private func noteDeletions(into b: OpaquePointer) {
    Self.deletionsLock.lock()
    defer { Self.deletionsLock.unlock() }
    var d = Self.loadDeletions()
    let library = PHPhotoLibrary.shared()
    if PHPhotoLibrary.authorizationStatus(for: .readWrite) == .authorized {
      if let data = d.token,
         let token = try? NSKeyedUnarchiver.unarchivedObject(ofClass: PHPersistentChangeToken.self, from: data),
         let changes = try? library.fetchPersistentChanges(since: token) {
        var gone = Set(d.pending)
        // The token of the last change read, not the library's current one: a deletion made
        // while these were being read is then in the next run's history, never skipped.
        var read: PHPersistentChangeToken? = token
        for change in changes {
          read = change.changeToken
          guard let details = try? change.changeDetails(for: .asset) else { continue }
          for id in details.deletedLocalIdentifiers {
            if let key = d.keys[id] { gone.insert(key) }
          }
        }
        d.pending = gone.sorted()
        d.token = read.flatMap { try? NSKeyedArchiver.archivedData(withRootObject: $0, requiringSecureCoding: true) }
      } else {
        // No history yet, or too old to read: from now on (nothing is taken for deleted).
        d.token = try? NSKeyedArchiver.archivedData(withRootObject: library.currentChangeToken, requiringSecureCoding: true)
      }
    } else {
      // Limited access: a photo taken out of the selection would read as deleted. Start again
      // from full access, if it is given.
      d.token = nil
    }
    var keys: [String: String] = [:]
    for (key, local) in lock.withLock({ localIDs }) { keys[local] = key }
    // Clear out's journal (#832 S7), by ledger key, once Photos itself no longer has the photo (not
    // the listing, which may be older than the delete). One never backed up has no copy to follow
    // it. Only with full access: a limited selection hides photos that are still there.
    let full = PHPhotoLibrary.authorizationStatus(for: .readWrite) == .authorized
    // A deliberate key lasts only while its deletion is waiting: one that never became pending
    // (its history unread) is dropped, so it can never later slip past the bulk guard.
    let pendingNow = Set(d.pending)
    var deliberateKeys = Set(d.deliberateKeys ?? []).intersection(pendingNow)
    var waiting: [String] = []
    let journal = d.deliberate ?? []
    let confirmed = Set(d.confirmed ?? [])
    let seenUnconfirmed = Set(d.unconfirmedGone ?? [])
    var unconfirmedGone: [String] = []
    var journalKeys = d.journalKeys ?? [:]
    let journalStill = full ? Self.inPhotos(journal) : Set(journal)
    for local in journal {
      if let key = keys[local] ?? d.keys[local], journalKeys[local] == nil { journalKeys[local] = key }
      if journalStill.contains(local) {
        waiting.append(local)
      } else if confirmed.contains(local) {
        if let key = journalKeys[local] { deliberateKeys.insert(key) }  // never backed up: no copy to follow
      } else if !seenUnconfirmed.contains(local) {
        waiting.append(local)
        unconfirmedGone.append(local)
      }
      // Gone and still not confirmed a run later: not Clear out's to vouch for.
    }
    d.deliberate = waiting.isEmpty ? nil : waiting
    d.unconfirmedGone = unconfirmedGone.isEmpty ? nil : unconfirmedGone
    journalKeys = journalKeys.filter { waiting.contains($0.key) }
    d.journalKeys = journalKeys.isEmpty ? nil : journalKeys
    let stillConfirmed = confirmed.intersection(waiting)
    d.confirmed = stillConfirmed.isEmpty ? nil : stillConfirmed.sorted()
    d.deliberateKeys = deliberateKeys.isEmpty ? nil : deliberateKeys.sorted()
    // A deletion whose photo this run's listing (taken before it) still names, though Photos no
    // longer has it: the core would take it for "in Photos again" and finish with it. Held for the
    // next run, whose listing will not name it.
    var listedLocal: [String: String] = [:]
    for (local, key) in keys { listedLocal[key] = local }
    let listedPending = d.pending.compactMap { listedLocal[$0] }
    let stillThere = full ? Self.inPhotos(listedPending) : Set(listedPending)
    let held = Set(d.pending.filter { key in listedLocal[key].map { !stillThere.contains($0) } ?? false })
    d.keys = keys
    Self.save(d)
    for key in d.pending where !held.contains(key) {
      _ = key.withCString { mv_backup_add_deleted(b, $0) }
      if deliberateKeys.contains(key) { _ = key.withCString { mv_backup_add_deliberate(b, $0) } }
    }
  }

  /// Which of these local identifiers Photos has now, hidden ones too.
  static func inPhotos(_ ids: [String]) -> Set<String> {
    guard !ids.isEmpty else { return [] }
    let options = PHFetchOptions()
    options.includeHiddenAssets = true
    var out = Set<String>()
    PHAsset.fetchAssets(withLocalIdentifiers: ids, options: options).enumerateObjects { a, _, _ in out.insert(a.localIdentifier) }
    return out
  }

  /// #832 S7: Clear out starts with a journal of only what Photos did delete: an id still in Photos
  /// is left from a bin the app did not see through (killed between the journal and the prompt).
  public static func withdrawUndeleted() {
    deletionsLock.withLock {
      var d = loadDeletions()
      guard let journal = d.deliberate, !journal.isEmpty,
            PHPhotoLibrary.authorizationStatus(for: .readWrite) == .authorized else { return }
      let still = inPhotos(journal)
      let left = journal.filter { !still.contains($0) }
      d.deliberate = left.isEmpty ? nil : left
      save(d)
    }
  }

  /// Drops the keys the run finished with: in the trash now, never backed up there, or in Photos again.
  private func deletionsHandled(by b: OpaquePointer) {
    final class Box { var keys = Set<String>() }
    let box = Box()
    mv_backup_deleted_done(b, { ctx, key in
      guard let ctx, let key else { return }
      Unmanaged<Box>.fromOpaque(ctx).takeUnretainedValue().keys.insert(String(cString: key))
    }, Unmanaged.passUnretained(box).toOpaque())
    guard !box.keys.isEmpty else { return }
    Self.deletionsLock.withLock {
      var d = Self.loadDeletions()
      d.pending.removeAll { box.keys.contains($0) }
      // Clear out's journal keeps a photo only until its deletion is handled.
      if let done = d.deliberateKeys?.filter({ !box.keys.contains($0) }) { d.deliberateKeys = done.isEmpty ? nil : done }
      Self.save(d)
    }
  }

  /// The originals as shot (§10b): the photo or video, a Live Photo's video, a RAW. Not Photos' edits.
  private static func originals(of asset: PHAsset) -> [(kind: String, name: String, resource: PHAssetResource)] {
    var out: [(String, String, PHAssetResource)] = []
    var used = Set<String>()
    for r in PHAssetResource.assetResources(for: asset) {
      let kind: String
      switch r.type {
      case .photo: kind = "photo"
      case .video: kind = "video"
      case .pairedVideo: kind = "live_video"
      case .alternatePhoto: kind = "raw"
      default: continue
      }
      // A name the service would refuse (a path, a hidden name) is made plain.
      var name = r.originalFilename.replacingOccurrences(of: "/", with: "_").replacingOccurrences(of: "\\", with: "_")
      while name.hasPrefix(".") { name.removeFirst() }
      if name.isEmpty { name = "\(kind).bin" }
      if name.utf8.count > 200 { name = String(name.suffix(120)) }
      guard used.insert(kind + "/" + name).inserted else { continue }
      out.append((kind, name, r))
    }
    return out
  }

  private static func jsonString(_ s: String) -> String {
    let data = (try? JSONSerialization.data(withJSONObject: [s])) ?? Data("[\"\"]".utf8)
    let text = String(decoding: data, as: UTF8.self)
    return String(text.dropFirst().dropLast())
  }

  /// The core's run thread: one original to `path`, from iCloud if need be, then its capture date.
  private func export(localID: String, index: Int, to path: String, cancel: OpaquePointer?, ymd: UnsafeMutablePointer<Int32>?) -> Int32 {
    guard let asset = PHAsset.fetchAssets(withLocalIdentifiers: [localID], options: nil).firstObject else {
      return Int32(MV_LINK_NOT_FOUND.rawValue)
    }
    let resources = Self.originals(of: asset)
    guard index < resources.count else { return Int32(MV_LINK_NOT_FOUND.rawValue) }
    let url = URL(fileURLWithPath: path)
    try? FileManager.default.removeItem(at: url)
    guard FileManager.default.createFile(atPath: path, contents: nil), let out = try? FileHandle(forWritingTo: url) else {
      return Int32(MV_LINK_INTERNAL.rawValue)
    }
    let options = PHAssetResourceRequestOptions()
    // iCloud-only originals: downloaded one at a time, then dropped; only on Wi-Fi unless asked.
    options.isNetworkAccessAllowed = lock.withLock { runAllowsNetwork }
    /// Shared with PhotoKit's queue: written there, read here, and the file closed under its lock.
    final class Export: @unchecked Sendable {
      let lock = NSLock()
      var failed = false
      var stopped = false
      var closed = false
      let out: FileHandle
      init(out: FileHandle) { self.out = out }
    }
    let box = Export(out: out)
    let done = DispatchSemaphore(value: 0)
    let manager = PHAssetResourceManager.default()
    let request = manager.requestData(for: resources[index].resource, options: options, dataReceivedHandler: { data in
      box.lock.withLock {
        if box.stopped || box.closed { return }
        if mv_backup_cancelled(cancel) != 0 { box.stopped = true; return }
        do { try box.out.write(contentsOf: data) } catch { box.failed = true; box.stopped = true }
      }
    }, completionHandler: { error in
      box.lock.withLock { if error != nil { box.failed = true } }
      done.signal()
    })
    while done.wait(timeout: .now() + .milliseconds(200)) == .timedOut {
      if mv_backup_cancelled(cancel) != 0 || box.lock.withLock({ box.stopped }) {
        manager.cancelDataRequest(request)
        _ = done.wait(timeout: .now() + .seconds(5))
        break
      }
    }
    let (failed, stopped) = box.lock.withLock { () -> (Bool, Bool) in
      box.closed = true
      try? box.out.close()
      return (box.failed, box.stopped)
    }
    if mv_backup_cancelled(cancel) != 0 { return Int32(MV_LINK_CANCELLED.rawValue) }
    if failed || stopped { return Int32(MV_LINK_INTERNAL.rawValue) }
    // Issue #817 (owner, 2026-12-14): a JPEG without its own date or place gets the ones Photos
    // shows, in its own tags, losslessly, before it is hashed and sent (as the Mac's backup does).
    // Only this scratch copy: Photos is never written. Anything else goes as it came.
    if resources[index].kind == "photo" {
      let place = asset.location.map {
        JpegCompletion.Place(latitude: $0.coordinate.latitude, longitude: $0.coordinate.longitude,
                             altitude: $0.verticalAccuracy >= 0 ? $0.altitude : nil)
      }
      _ = JpegCompletion.complete(fileAt: url, taken: asset.creationDate, place: place)
    }
    if let ymd, let date = Self.captureDate(of: url, kind: resources[index].kind) {
      ymd[0] = Int32(date.0); ymd[1] = Int32(date.1); ymd[2] = Int32(date.2)
    }
    return Int32(MV_LINK_OK.rawValue)
  }

  /// §10b: the date where it was taken, which does not change with the phone's time zone. A photo's
  /// EXIF DateTimeOriginal is that local time already; a video's QuickTime creation date carries its offset.
  private static func captureDate(of url: URL, kind: String) -> (Int, Int, Int)? {
    func parse(_ text: String) -> (Int, Int, Int)? {
      let digits = text.prefix(10).split(whereSeparator: { $0 == ":" || $0 == "-" }).compactMap { Int($0) }
      guard digits.count == 3, (1900...9999).contains(digits[0]) else { return nil }
      let c = DateComponents(calendar: Calendar(identifier: .gregorian), year: digits[0], month: digits[1], day: digits[2])
      guard c.isValidDate else { return nil }  // 2024:02:31 is no date
      return (digits[0], digits[1], digits[2])
    }
    if kind == "photo" || kind == "raw" {
      guard let source = CGImageSourceCreateWithURL(url as CFURL, nil),
            let props = CGImageSourceCopyPropertiesAtIndex(source, 0, nil) as? [CFString: Any],
            let exif = props[kCGImagePropertyExifDictionary] as? [CFString: Any],
            let original = exif[kCGImagePropertyExifDateTimeOriginal] as? String else { return nil }
      return parse(original)
    }
    let asset = AVURLAsset(url: url)
    final class Found: @unchecked Sendable {
      let lock = NSLock()
      var value: (Int, Int, Int)?
    }
    let found = Found()
    let wait = DispatchSemaphore(value: 0)
    let task = Task.detached {
      if let items = try? await asset.load(.metadata) {
        for item in items where item.identifier == .quickTimeMetadataCreationDate {
          if let text = try? await item.load(.stringValue), let d = parse(text) { found.lock.withLock { found.value = d } }
        }
      }
      wait.signal()
    }
    if wait.wait(timeout: .now() + .seconds(5)) == .timedOut { task.cancel() }
    return found.lock.withLock { found.value }
  }

  private func report(_ s: mv_backup_status) {
    let name = withUnsafeBytes(of: s.current) { raw -> String in
      guard let base = raw.baseAddress else { return "" }
      return String(cString: base.assumingMemoryBound(to: CChar.self))
    }
    let others = withUnsafeBytes(of: s.others) { raw -> [String] in
      guard let base = raw.baseAddress else { return [] }
      return String(cString: base.assumingMemoryBound(to: CChar.self)).split(separator: "\n").map(String.init)
    }
    lock.withLock {
      runCounts = RunCounts(copied: Int(s.copied), trashed: Int(s.trashed), byOther: Int(s.by_other),
                            elsewhere: Int(s.elsewhere), undated: Int(s.unstamped), others: others)
    }
    change {
      if s.state != 0 { $0.state = Self.state(s.state) }  // idle comes only from a stop: finishStopped says why
      $0.retrying = Int(s.retrying)
      $0.retried = Int(s.retried)
      $0.total = Int(s.total)
      $0.backedUp = Int(s.backed_up)
      $0.currentFraction = s.current_fraction
      $0.currentName = name.isEmpty ? nil : name
    }
  }

  private static func state(_ raw: Int32) -> BackupState {
    switch raw {
    case 1: .checking
    case 2: .running
    case 3: .done
    case 4: .pausedOffWiFi
    case 5: .folderNotAllowed
    case 6: .limitReached
    case 7: .nasFull
    case 8: .unreachable
    case 9: .serviceTooOld
    case 10: .folderGone
    case 11: .noPhotosAccess
    case 12: .done
    default: .off
    }
  }

  // MARK: Plumbing

  /// The core's backup handle for the paired library, opened once per library, one open at a time.
  private func openHandle() async -> BackupHandle? {
    guard let link = await connection.awaitLink() else { return nil }
    let library = connection.libraryID
    let task: Task<BackupHandle?, Never> = lock.withLock {
      if let h = handle, h.library == library, h.link === link { return Task { h } }
      if let pending = opening { return pending }
      let sample = connection.current.isSample
      let t = Task<BackupHandle?, Never> { [weak self] in
        guard let self else { return nil }
        let opened: BackupHandle? = await self.onQueue {
          for url in [Self.root, Self.scratch] {
            try? FileManager.default.createDirectory(at: url, withIntermediateDirectories: true,
                                                     attributes: [.protectionKey: FileProtectionType.completeUntilFirstUserAuthentication])
            var u = url
            var values = URLResourceValues()
            values.isExcludedFromBackup = true
            try? u.setResourceValues(values)
          }
          let raw: OpaquePointer? = Self.ledger.path.withCString { ledger in
            Self.scratch.path.withCString { scratch in
              library.withCString { id in
                Self.sampleNAS.path.withCString { nas in
                  var c = mv_backup_config(ledger_path: ledger, scratch_dir: scratch, library_id: id, sample_folder: sample ? nas : nil)
                  return mv_backup_open(link.raw, &c)
                }
              }
            }
          }
          return raw.map { BackupHandle(raw: $0, link: link, library: library) }
        }
        // The old one closes when its last user lets go (a run in flight keeps it).
        self.lock.withLock {
          self.handle = opened
          self.opening = nil
        }
        return opened
      }
      opening = t
      return t
    }
    return await task.value
  }

  /// Forget (and a new pairing over this library): stop, wait, remove the ledger and the sample folder.
  private func removeForForget() async {
    stop(because: .other)
    // No folder first: a run a folder choice queued on the main thread (begin) then never starts.
    change { $0.folder = nil }
    lock.withLock { restartPending = false }
    while lock.withLock({ running }) { try? await Task.sleep(for: .milliseconds(50)) }
    _ = await lock.withLock({ opening })?.value
    var old: BackupHandle? = lock.withLock {
      let h = handle
      handle = nil
      localIDs = [:]
      return h
    }
    old = nil  // closed here unless a folder listing still holds it for a moment
    _ = old
    await onQueue {
      Self.sampleNAS.path.withCString { nas in Self.ledger.path.withCString { mv_backup_remove_local(nas, $0) } }
      try? FileManager.default.removeItem(at: Self.deletionsFile)
      self.listingCache.removeAll()
      try? FileManager.default.removeItem(at: Self.scratch)
    }
    for key in [Key.folderID, Key.folderLabel, Key.library, Key.lastRun] { defaults.removeObject(forKey: key) }
    change {
      $0 = BackupSnapshot(layout: $0.layout, automatic: $0.automatic, allowsSleep: $0.allowsSleep)
    }
  }

  private func pathChanged(_ path: NWPath) {
    // Low Data Mode Wi-Fi is still Wi-Fi: the person's own network to their own NAS.
    let wifi = path.status == .satisfied && !path.isExpensive
    let was = lock.withLock { () -> Bool in
      let was = onWiFi
      onWiFi = wifi
      return was
    }
    if wifi && !was {
      if current.state == .pausedOffWiFi { change { $0.state = .off } }
      startIfAutomatic()
    } else if !wifi && was && !connection.current.isSample {
      stop(because: .offWiFi)  // never over mobile data unless asked; it goes on from here on Wi-Fi
    }
  }

  private func updateIdleTimer() {
    let awake = lock.withLock { running && !snapshot.allowsSleep }
    Task { @MainActor in UIApplication.shared.isIdleTimerDisabled = awake }
  }

  /// Changes the state and tells the listeners. A run reports on every piece of a file it sends
  /// (many a second on a fast network); each one the screens took redrew them and every app screen
  /// lagged while the phone backed up. So a change that only moves the counts goes out at most
  /// `progressInterval` apart, the latest one in a trailing send; anything else goes at once.
  /// Every send goes out on `publishQueue` in the order it was taken under `lock`, so a trailing
  /// send never lands after a newer state (the run's end) sent from another thread.
  private func change(_ body: (inout BackupSnapshot) -> Void) {
    lock.withLock {
      body(&snapshot)
      takePublish(force: false)
    }
  }

  static let progressInterval: DispatchTimeInterval = .milliseconds(250)
  private var published: BackupSnapshot?   // the last one sent (under `lock`)
  private var publishedAt = DispatchTime(uptimeNanoseconds: 0)
  private var trailingSend = false         // a held-back change waits to be sent
  private let publishQueue = DispatchQueue(label: "mediaviewer.backup.publish", qos: .utility)

  /// Under `lock`: queues the send, unless nothing is new or it is held back for the trailing send.
  private func takePublish(force: Bool) {
    guard snapshot != published else { return }
    let now = DispatchTime.now()
    if !force, let last = published, last.sameButProgress(snapshot), now < publishedAt + Self.progressInterval {
      if !trailingSend {
        trailingSend = true
        publishQueue.asyncAfter(deadline: publishedAt + Self.progressInterval) { [weak self] in
          guard let self else { return }
          self.lock.withLock {
            self.trailingSend = false
            self.takePublish(force: true)
          }
        }
      }
      return
    }
    published = snapshot
    publishedAt = now
    let (value, list) = (snapshot, Array(listeners.values))
    publishQueue.async { [weak self] in
      list.forEach { $0.yield(value) }
      self?.reportContinued(value)
    }
  }

  private func onQueue<T>(_ body: @escaping @Sendable () -> T) async -> T {
    await withCheckedContinuation { c in queue.async { c.resume(returning: body()) } }
  }

  private func onQueue<T>(_ body: @escaping @Sendable () throws -> T) async throws -> T {
    try await withCheckedThrowingContinuation { c in
      queue.async {
        do { c.resume(returning: try body()) } catch { c.resume(throwing: error) }
      }
    }
  }
}

private extension BackupSnapshot {
  /// The same but for how far the run has got: the counts, the file under way, the listing's count.
  /// Whether there is a total, a file or a listing at all still counts (the strip comes and goes with them).
  func sameButProgress(_ other: BackupSnapshot) -> Bool { withoutProgress == other.withoutProgress }

  private var withoutProgress: BackupSnapshot {
    var s = self
    s.backedUp = 0
    s.total = total > 0 ? 1 : 0
    s.currentName = currentName == nil ? nil : ""
    s.currentFraction = 0
    s.listing = listing.map { BackupListing(looked: 0, of: $0.of) }
    return s
  }
}

#if os(iOS)
@available(iOS 26.0, *)
private final class BackupContinuedTask: ContinuedTaskHandle {
  private let task: BGContinuedProcessingTask
  init(_ task: BGContinuedProcessingTask) { self.task = task }
  func complete(success: Bool) { task.setTaskCompleted(success: success) }
  func progress(done: Int64, total: Int64) {
    task.progress.totalUnitCount = total
    task.progress.completedUnitCount = min(done, total)
  }
  func describe(_ subtitle: String) { task.updateTitle("Backing up photos", subtitle: subtitle) }
}
#endif
