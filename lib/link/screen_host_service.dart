import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:bao_link/bao_link.dart';
import 'package:bao_screen/bao_screen.dart';
import 'package:flutter/foundation.dart';

import 'virtual_display_manager.dart';

/// Visible desktop status indicator while a paired phone is viewing or
/// controlling this computer's screen.
@immutable
class RemoteScreenSessionBanner {
  const RemoteScreenSessionBanner({
    required this.deviceId,
    required this.deviceName,
    required this.controlling,
    required this.displayName,
  });

  final String deviceId;
  final String deviceName;
  final bool controlling;
  final String displayName;

  RemoteScreenSessionBanner copyWith({
    String? deviceId,
    String? deviceName,
    bool? controlling,
    String? displayName,
  }) => RemoteScreenSessionBanner(
    deviceId: deviceId ?? this.deviceId,
    deviceName: deviceName ?? this.deviceName,
    controlling: controlling ?? this.controlling,
    displayName: displayName ?? this.displayName,
  );

  @override
  bool operator ==(Object other) =>
      other is RemoteScreenSessionBanner &&
      other.deviceId == deviceId &&
      other.deviceName == deviceName &&
      other.controlling == controlling &&
      other.displayName == displayName;

  @override
  int get hashCode =>
      Object.hash(deviceId, deviceName, controlling, displayName);

  @override
  String toString() =>
      'RemoteScreenSessionBanner(deviceId: $deviceId, deviceName: $deviceName, '
      'controlling: $controlling, displayName: $displayName)';
}

/// Manages the desktop end of remote screen preview and control sessions over
/// [LinkChannel], backed by [BaoScreenHost].
///
/// Enforces desktop privacy toggles ([allowView], [allowControl]), OS-level
/// screen/input permissions, single active session ownership, demand-driven
/// backpressure (`maxInFlight = 1`), and dynamic rate/path adaptation.
class ScreenHostService extends ChangeNotifier {
  ScreenHostService({
    BaoScreenHost? host,
    VirtualDisplayDriverFetcher? driverFetcher,
    this.virtualDisplayPollInterval = const Duration(milliseconds: 250),
    this.virtualDisplayReadyTimeout = const Duration(seconds: 4),
    this.virtualDisplayIdleDisableDelay = const Duration(seconds: 2),
    this.resolutionSettleDelay = const Duration(milliseconds: 250),
  }) : _host = host,
       _ownsHost = host == null,
       _driverFetcher = driverFetcher ?? VirtualDisplayDriverFetcher();

  BaoScreenHost? _host;
  final bool _ownsHost;
  final VirtualDisplayDriverFetcher _driverFetcher;
  final Duration virtualDisplayPollInterval;
  final Duration virtualDisplayReadyTimeout;
  final Duration virtualDisplayIdleDisableDelay;
  final Duration resolutionSettleDelay;

  bool _allowView = false;
  bool _allowControl = false;
  bool _autoVirtualDisplay = true;
  ScreenPermissions? _permissions;
  VirtualDisplayStatus? _virtualDisplayStatus;
  bool _virtualDisplayBusy = false;
  String? _virtualDisplayError;
  bool _virtualDisplayOwned = false;
  int _virtualDisplayDisableFailures = 0;
  Timer? _virtualDisplayDisableTimer;
  final Map<int, ({int width, int height, String? stableId})> _savedResolutions = {};
  bool _disposed = false;
  int _generation = 0;
  Future<void> _channelSetupQueue = Future<void>.value();
  Future<void> _resolutionQueue = Future<void>.value();
  Future<void> _captureMutationQueue = Future<void>.value();

  _ActiveScreenSession? _activeSession;

  final ValueNotifier<RemoteScreenSessionBanner?> _activeBanner = ValueNotifier(
    null,
  );

  /// Whether paired devices are allowed to view this desktop's screen.
  bool get allowView => _allowView;

  /// Whether paired devices are allowed to inject mouse and keyboard input
  /// (requires [allowView]).
  bool get allowControl => _allowView && _allowControl;

  /// Whether BaoCode should automatically enable an installed headless virtual
  /// display when a remote screen request finds 0 displays and disable it once
  /// the session ends.
  bool get autoVirtualDisplay => _autoVirtualDisplay;

  /// Last queried Windows virtual display driver status, or null before
  /// [refreshVirtualDisplayStatus] runs.
  VirtualDisplayStatus? get virtualDisplayStatus => _virtualDisplayStatus;

  /// Whether a virtual display install/uninstall operation is in progress.
  bool get virtualDisplayBusy => _virtualDisplayBusy;

  /// Error message from the most recent virtual display install/uninstall.
  String? get virtualDisplayError => _virtualDisplayError;

  /// Whether the current virtual display was enabled automatically by BaoCode.
  bool get virtualDisplayOwned => _virtualDisplayOwned;

  /// Last checked OS permissions, or null before [refreshPermissions] runs.
  ScreenPermissions? get permissions => _permissions;

  /// Whether a remote screen stream is currently active.
  bool get isActive => _activeSession != null;

  /// Current top-banner state for the desktop window, or null when idle.
  ValueListenable<RemoteScreenSessionBanner?> get activeBanner => _activeBanner;

  BaoScreenHost? _ensureHost() {
    if (_disposed) return null;
    if (_host case final host?) return host;
    try {
      final created = MethodChannelBaoScreenHost();
      _host = created;
      unawaited(created.setRemoteControlAllowed(allowControl));
      return created;
    } on FlutterError {
      // Pure Dart unit tests without an initialized ServicesBinding.
      return null;
    } on StateError {
      return null;
    }
  }

  /// Updates [allowView] and/or [allowControl].
  ///
  /// Disabling viewing also disables control and immediately tears down any
  /// active stream. Changing control permission while streaming immediately
  /// updates the banner and pushes a [StatusJsonPacket] to the connected peer.
  void configure({
    bool? allowView,
    bool? allowControl,
    bool? autoVirtualDisplay,
  }) {
    final prevView = _allowView;
    final prevControl = this.allowControl;
    final prevAutoVdd = _autoVirtualDisplay;

    if (allowView != null) {
      _allowView = allowView;
      if (!_allowView) {
        _allowControl = false;
      }
    }
    if (allowControl != null) {
      _allowControl = _allowView && allowControl;
    }
    if (autoVirtualDisplay != null) {
      _autoVirtualDisplay = autoVirtualDisplay;
    }

    final changed =
        prevView != _allowView ||
        prevControl != this.allowControl ||
        prevAutoVdd != _autoVirtualDisplay;
    if (!_allowView && _activeSession != null) {
      unawaited(stopAll());
    } else if (changed && _activeSession != null) {
      _activeSession!.onPermissionsOrPolicyChanged();
    }
    if (prevAutoVdd && !_autoVirtualDisplay && _activeSession == null) {
      _scheduleVirtualDisplayDisable();
    }
    if (prevControl != this.allowControl || prevView != _allowView) {
      final host = _host;
      if (host != null) {
        unawaited(host.setRemoteControlAllowed(this.allowControl));
      }
    }
    if (changed) {
      _notify();
    }
  }

  Future<Map<String, Object?>> getRemotePrivacyConfig() async {
    final host = _ensureHost();
    if (host == null) return const <String, Object?>{'supported': false};
    return host.getRemotePrivacyConfig();
  }

  Future<bool> setRemotePrivacyConfig({
    bool? enabled,
    bool? lockOnExit,
    bool? autoUnlock,
  }) async {
    final host = _ensureHost();
    if (host == null) return false;
    return host.setRemotePrivacyConfig(
      enabled: enabled,
      lockOnExit: lockOnExit,
      autoUnlock: autoUnlock,
    );
  }

  Future<({bool ok, String? error})> setRemotePrivacyUnlockCredential({
    required String password,
    bool skipVerify = false,
  }) async {
    final host = _ensureHost();
    if (host == null) return (ok: false, error: 'unsupported');
    return host.setRemotePrivacyUnlockCredential(
      password: password,
      skipVerify: skipVerify,
    );
  }

  Future<bool> clearRemotePrivacyUnlockCredential() async {
    final host = _ensureHost();
    if (host == null) return false;
    return host.clearRemotePrivacyUnlockCredential();
  }

  void setAllowView(bool value) => configure(allowView: value);

  void setAllowControl(bool value) => configure(allowControl: value);

  void setAutoVirtualDisplay(bool value) =>
      configure(autoVirtualDisplay: value);

  /// Queries the host OS for virtual display driver and service status.
  Future<VirtualDisplayStatus> refreshVirtualDisplayStatus() async {
    final host = _ensureHost();
    if (host == null) {
      return _virtualDisplayStatus ?? VirtualDisplayStatus.unsupported;
    }
    final next = await host.getVirtualDisplayStatus();
    if (_disposed) return next;
    final changed = _virtualDisplayStatus != next;
    _virtualDisplayStatus = next;
    if (changed) _notify();
    return next;
  }

  /// Downloads (with SHA-256 verification) and installs the signed Windows
  /// virtual display driver plus auto-toggle service (triggers one-time UAC).
  Future<VirtualDisplayActionResult> installVirtualDisplay({
    VirtualDisplayDriverPackage? packageOverride,
  }) async {
    if (_virtualDisplayBusy) {
      return const VirtualDisplayActionResult(ok: false, error: 'busy');
    }
    final host = _ensureHost();
    if (host == null) return VirtualDisplayActionResult.unsupported;

    final pkg =
        packageOverride ?? VirtualDisplayDriverPackage.forCurrentPlatform();
    if (pkg == null) return VirtualDisplayActionResult.unsupported;

    _virtualDisplayBusy = true;
    _virtualDisplayError = null;
    _notify();

    ({Directory tempRoot, String driverDir})? extracted;
    try {
      extracted = await _driverFetcher.fetchAndExtract(pkg);
      if (_disposed) {
        return const VirtualDisplayActionResult(ok: false, error: 'disposed');
      }
      final res = await _enqueueChannelSetup(() async {
        if (_disposed) {
          return const VirtualDisplayActionResult(
            ok: false,
            error: 'disposed',
          );
        }
        if (_activeSession != null) {
          return const VirtualDisplayActionResult(
            ok: false,
            error: 'screen_active',
          );
        }
        return host.installVirtualDisplay(driverDir: extracted!.driverDir);
      });
      if (_disposed) return res;
      if (!res.ok) {
        _virtualDisplayError = res.error ?? 'install_failed';
      } else {
        _virtualDisplayError = null;
        _autoVirtualDisplay = true;
      }
      await refreshVirtualDisplayStatus();
      return res;
    } catch (e) {
      if (!_disposed) {
        _virtualDisplayError = '$e';
      }
      return VirtualDisplayActionResult(ok: false, error: '$e');
    } finally {
      if (extracted != null) {
        try {
          await extracted.tempRoot.delete(recursive: true);
        } catch (_) {}
      }
      _virtualDisplayBusy = false;
      _notify();
    }
  }

  /// Uninstalls the managed Windows virtual display driver and service.
  Future<VirtualDisplayActionResult> uninstallVirtualDisplay() async {
    if (_virtualDisplayBusy) {
      return const VirtualDisplayActionResult(ok: false, error: 'busy');
    }
    if (_activeSession != null) {
      return const VirtualDisplayActionResult(ok: false, error: 'screen_active');
    }
    final host = _ensureHost();
    if (host == null) return VirtualDisplayActionResult.unsupported;

    _virtualDisplayBusy = true;
    _virtualDisplayError = null;
    _notify();

    try {
      _virtualDisplayDisableTimer?.cancel();
      _virtualDisplayDisableTimer = null;
      final res = await _enqueueChannelSetup(() async {
        if (_disposed) {
          return const VirtualDisplayActionResult(
            ok: false,
            error: 'disposed',
          );
        }
        if (_activeSession != null) {
          return const VirtualDisplayActionResult(
            ok: false,
            error: 'screen_active',
          );
        }
        return host.uninstallVirtualDisplay();
      });
      if (_disposed) return res;
      if (!res.ok) {
        _virtualDisplayError = res.error ?? 'uninstall_failed';
        if (_virtualDisplayOwned) _scheduleVirtualDisplayDisable();
      } else {
        _virtualDisplayOwned = false;
        _virtualDisplayDisableFailures = 0;
      }
      await refreshVirtualDisplayStatus();
      return res;
    } catch (e) {
      if (!_disposed) {
        _virtualDisplayError = '$e';
      }
      return VirtualDisplayActionResult(ok: false, error: '$e');
    } finally {
      _virtualDisplayBusy = false;
      _notify();
    }
  }

  /// Current [LinkScreenCapability] advertised to paired phones in [LinkState].
  LinkScreenCapability capability() {
    final perms = _permissions;
    final permScreen = perms?.screen ?? true;
    final permInput = perms?.input ?? true;
    return LinkScreenCapability(
      enabled: _allowView,
      canControl: _allowView && _allowControl && permInput,
      permissionScreen: permScreen,
      permissionInput: permInput,
      viewing: _activeSession != null,
    );
  }

  /// Refreshes OS screen/input permissions via [BaoScreenHost.checkPermissions].
  Future<ScreenPermissions> refreshPermissions() async {
    final host = _ensureHost();
    if (host == null) return _permissions ?? ScreenPermissions.unsupported;
    final next = await host.checkPermissions();
    if (_disposed) return next;
    final changed = _permissions != next;
    _permissions = next;
    if (changed) {
      _activeSession?.onPermissionsOrPolicyChanged();
      _notify();
    }
    return next;
  }

  /// Prompts the OS for screen and/or input permissions where supported.
  Future<ScreenPermissions> requestPermissions({
    bool screen = true,
    bool input = false,
  }) async {
    final host = _ensureHost();
    if (host == null) return _permissions ?? ScreenPermissions.unsupported;
    final next = await host.requestPermissions(screen: screen, input: input);
    if (_disposed) return next;
    final changed = _permissions != next;
    _permissions = next;
    if (changed) {
      _activeSession?.onPermissionsOrPolicyChanged();
      _notify();
    }
    return next;
  }

  /// Opens the platform privacy settings pane for [kind].
  Future<bool> openPermissionSettings(ScreenPermissionKind kind) async {
    final host = _ensureHost();
    if (host == null) return false;
    return host.openPermissionSettings(kind);
  }

  /// Answers [LinkMethods.screenStatus] with current settings, OS permissions,
  /// and available displays.
  Future<Map<String, Object?>> getStatus() async {
    final perms = await refreshPermissions();
    final host = _ensureHost();
    final displays = host == null
        ? const <ScreenDisplay>[]
        : await host.listDisplays();
    final activeDisplay =
        _activeSession?.activeDisplay ??
        (displays.isEmpty ? null : _pickDisplay(displays, null));
    return {
      'enabled': _allowView,
      'canControl': _allowView && _allowControl && perms.input,
      'allowView': _allowView,
      'allowControl': _allowView && _allowControl,
      'viewing': _activeSession != null,
      'controlling': _activeBanner.value?.controlling ?? false,
      'permissionScreen': perms.screen,
      'permissionInput': perms.input,
      'platform': perms.platform,
      'permissions': perms.toJson(),
      'displays': [for (final d in displays) d.toJson()],
      if (activeDisplay != null) 'activeDisplay': activeDisplay.id,
    };
  }

  /// Reads desktop clipboard text for [LinkMethods.screenClipboardRead].
  Future<String> readClipboard() async {
    if (!_allowView) {
      throw const LinkRemoteException(
        'disabled',
        'Remote screen viewing is disabled on desktop',
      );
    }
    final host = _ensureHost();
    if (host == null) return '';
    return await host.readClipboard() ?? '';
  }

  /// Writes [text] to the desktop clipboard (and optionally triggers paste) for
  /// [LinkMethods.screenClipboardWrite]. Allowed only when [allowControl] is
  /// enabled.
  Future<bool> writeClipboard(String text, {bool paste = false}) async {
    if (!allowControl) {
      throw const LinkRemoteException(
        'disabled',
        'Remote control is disabled on desktop',
      );
    }
    final host = _ensureHost();
    if (host == null) return false;
    final wrote = await host.writeClipboard(text);
    if (wrote && paste) {
      final perms = _permissions ?? await refreshPermissions();
      if (perms.input &&
          allowControl &&
          !(_activeSession?.localInputActive ?? false)) {
        await host.injectInputEvent(
          const ShortcutEvent(shortcut: ScreenShortcut.paste),
        );
      }
    }
    return wrote;
  }

  /// Lists supported OS resolution modes for [displayId] (or the active
  /// display) for [LinkMethods.screenListModes].
  Future<Map<String, Object?>> listDisplayModes({int? displayId}) async {
    if (!_allowView) {
      throw const LinkRemoteException(
        'disabled',
        'Remote screen viewing is disabled on desktop',
      );
    }
    final host = _ensureHost();
    if (host == null) {
      return {'displayId': displayId ?? 0, 'modes': const <Object?>[]};
    }
    final requestedId = displayId ?? _activeSession?.activeDisplay.id;
    final displays = await host.listDisplays();
    if (displays.isEmpty) {
      return {
        'displayId': requestedId ?? 0,
        'modes': const <Object?>[],
        if (requestedId != null) 'ok': false,
      };
    }
    final targetDisplay = requestedId == null
        ? _pickDisplay(displays, null)
        : _findDisplay(displays, requestedId);
    if (targetDisplay == null) {
      return {
        'displayId': requestedId,
        'modes': const <Object?>[],
        'ok': false,
        'error': 'display_changed',
      };
    }
    final targetId = targetDisplay.id;
    final modes = await host.listDisplayModes(targetId);
    return {
      'displayId': targetId,
      'modes': [for (final m in modes) m.toJson()],
    };
  }

  /// Switches the given (or active) desktop monitor to [width]×[height] for
  /// [LinkMethods.screenSetResolution]. Physical displays are saved before the
  /// first change and restored automatically when the remote session closes.
  Future<Map<String, Object?>> setDisplayResolution({
    int? displayId,
    required int width,
    required int height,
  }) {
    if (_disposed) {
      return Future.value({'ok': false, 'error': 'disposed'});
    }
    return _enqueueResolutionOperation(
      () => _setDisplayResolution(
        displayId: displayId,
        width: width,
        height: height,
      ),
    );
  }

  Future<Map<String, Object?>> _setDisplayResolution({
    int? displayId,
    required int width,
    required int height,
  }) async {
    if (_disposed) return {'ok': false, 'error': 'disposed'};
    if (!allowControl) {
      throw const LinkRemoteException(
        'disabled',
        'Remote control is disabled on desktop',
      );
    }
    if (width < 640 || height < 480) {
      return {'ok': false};
    }
    final host = _ensureHost();
    if (host == null) return {'ok': false};

    final requestedId = displayId ?? _activeSession?.activeDisplay.id;
    final displays = await host.listDisplays();
    if (_disposed) return {'ok': false, 'error': 'disposed'};
    if (displays.isEmpty) {
      return {
        'ok': false,
        'displayId': ?requestedId,
        'error': 'display_changed',
      };
    }
    final targetDisplay = requestedId == null
        ? _pickDisplay(displays, null)
        : _findDisplay(displays, requestedId);
    if (targetDisplay == null) {
      return {
        'ok': false,
        'displayId': requestedId,
        'error': 'display_changed',
      };
    }
    final targetId = targetDisplay.id;

    // Record the original resolution of physical (non-auto-VDD) monitors before
    // the first remote change so we can restore it on disconnect/dispose.
    var savedHere = false;
    if (!_virtualDisplayOwned && !_savedResolutions.containsKey(targetId)) {
      int origW = targetDisplay.width;
      int origH = targetDisplay.height;
      final modes = await host.listDisplayModes(targetId);
      if (_disposed) return {'ok': false, 'error': 'disposed'};
      for (final m in modes) {
        if (m.current && m.width > 0 && m.height > 0) {
          origW = m.width;
          origH = m.height;
          break;
        }
      }
      if (origW > 0 && origH > 0 && (origW != width || origH != height)) {
        if (targetDisplay.stableId?.isNotEmpty != true) {
          return {
            'ok': false,
            'displayId': targetId,
            'error': 'display_identity_unavailable',
          };
        }
        _savedResolutions[targetId] = (
          width: origW,
          height: origH,
          stableId: targetDisplay.stableId,
        );
        savedHere = true;
      }
    }

    if (_disposed) {
      if (savedHere) _savedResolutions.remove(targetId);
      return {'ok': false, 'error': 'disposed'};
    }

    final ok = await host.setDisplayResolution(
      displayId: targetId,
      width: width,
      height: height,
    );
    if (!ok) {
      if (savedHere) {
        _savedResolutions.remove(targetId);
      }
      return {'ok': false};
    }

    final activeSession = _activeSession;
    if (activeSession != null && activeSession.activeDisplay.id == targetId) {
      if (resolutionSettleDelay > Duration.zero) {
        await Future<void>.delayed(resolutionSettleDelay);
      }
      if (!_disposed &&
          identical(_activeSession, activeSession) &&
          !activeSession.isClosed) {
        final reloaded = await activeSession.reloadAfterResolutionChange();
        if (!reloaded) {
          return {
            'ok': false,
            'displayId': targetId,
            'error': 'capture_restart_failed',
          };
        }
      }
    }

    return {
      'ok': true,
      'displayId': targetId,
      'width': width,
      'height': height,
    };
  }

  /// Handles an incoming [LinkMethods.screenStream] duplex binary channel from
  /// a paired phone.
  Future<Map<String, Object?>> handleChannel(
    LinkPeer peer,
    String deviceName,
    Map<String, Object?> params,
    LinkChannel channel,
  ) async {
    if (_disposed || !_allowView) {
      throw const LinkRemoteException(
        'disabled',
        'Remote screen viewing is disabled on desktop',
      );
    }
    if (_virtualDisplayBusy) {
      throw const LinkRemoteException(
        'busy',
        'A virtual display operation is in progress',
      );
    }
    final host = _ensureHost();
    if (host == null) {
      throw const LinkRemoteException(
        'unsupported',
        'Remote screen capture is not available on this platform',
      );
    }

    final myGeneration = ++_generation;
    _virtualDisplayDisableTimer?.cancel();
    _virtualDisplayDisableTimer = null;
    return _enqueueChannelSetup(
      () => _handleChannelSetup(
        peer,
        deviceName,
        params,
        channel,
        host,
        myGeneration,
      ),
    );
  }

  Future<Map<String, Object?>> _handleChannelSetup(
    LinkPeer peer,
    String deviceName,
    Map<String, Object?> params,
    LinkChannel channel,
    BaoScreenHost host,
    int myGeneration,
  ) async {
    if (_disposed || !_allowView) {
      throw const LinkRemoteException(
        'disabled',
        'Remote screen viewing is disabled on desktop',
      );
    }

    final perms = await refreshPermissions();
    if (_disposed || !_allowView) {
      throw const LinkRemoteException(
        'disabled',
        'Remote screen viewing is disabled on desktop',
      );
    }
    if (!perms.screen) {
      throw LinkRemoteException(
        'permissionRequired',
        jsonEncode({
          'screen': perms.screen,
          'input': perms.input,
          'platform': perms.platform,
        }),
      );
    }

    var displays = await host.listDisplays();
    if (_disposed ||
        myGeneration != _generation ||
        channel.isClosed ||
        peer.isClosed) {
      throw const LinkRemoteException(
        'cancelled',
        'Remote screen session was cancelled',
      );
    }
    var activatedVddThisCall = false;
    var captureAttempted = false;
    try {
    if (displays.isEmpty && _autoVirtualDisplay) {
      final vdd = await refreshVirtualDisplayStatus();
      if (vdd.readyForAutoToggle) {
        final enableRes = await host.setVirtualDisplayEnabled(true);
        if (enableRes.ok) {
          _virtualDisplayOwned = true;
          _virtualDisplayDisableFailures = 0;
          activatedVddThisCall = true;
          displays = await _waitForDisplays(host);
          if (displays.isNotEmpty) {
            unawaited(refreshVirtualDisplayStatus());
          }
        }
      }
    }
    if (_disposed ||
        myGeneration != _generation ||
        channel.isClosed ||
        peer.isClosed) {
      throw const LinkRemoteException(
        'cancelled',
        'Remote screen session was cancelled',
      );
    }
    if (displays.isEmpty) {
      throw const LinkRemoteException('noDisplay', 'No displays available');
    }
    final requestedDisplay = params['displayId'] ?? params['display'];
    await _closeActiveSession();
    // Closing a session may restore a physical mode or finish a privacy/VDD
    // transition. Wait for that work, then resolve the phone's selection from
    // the current topology instead of reusing an id from before teardown.
    await _resolutionQueue;
    displays = await host.listDisplays();

    if (_disposed ||
        myGeneration != _generation ||
        channel.isClosed ||
        peer.isClosed ||
        !_allowView) {
      throw const LinkRemoteException(
        'cancelled',
        'Remote screen session was cancelled',
      );
    }
    if (displays.isEmpty) {
      throw const LinkRemoteException('noDisplay', 'No displays available');
    }
    // A phone may remember a displayId from before a virtual or external
    // display detached (or send 0 for default). Fall back to the active/primary
    // display so opening the stream succeeds and refreshes the phone's list.
    final selected = _pickDisplay(displays, requestedDisplay);

    final initialMode = ScreenMode.fromName(params['mode'] as String?);
    final linkPath = await peer.connection.path();
    final screenPath = _toScreenLinkPath(linkPath.kind);
    final rateController = ScreenRateController(
      mode: initialMode,
      path: screenPath,
      maxInFlight: 1,
    );

    final initialOverride = _parseInitialConfigOverride(params);
    if (initialOverride != null) {
      rateController.applyClientConfig(initialOverride);
    }

    final profile = rateController.currentProfile;
    await host.setRemoteControlAllowed(
      _allowView && _allowControl && perms.input,
    );
    captureAttempted = true;
    final capture = await _enqueueCaptureMutation(
      () => host.startCapture(
        displayId: selected.id,
        maxWidth: profile.maxWidth,
        maxHeight: profile.maxHeight,
        fps: profile.fps,
        bitrateKbps: profile.bitrateKbps,
      ),
    );

    if (!capture.ok) {
      if (capture.error == 'capture_denied_170') {
        throw const LinkRemoteException(
          'busy',
          'Screen privacy mode is busy or display restoration is pending. '
          'Wait for restoration, then reconnect (capture_denied_170).',
        );
      }
      throw LinkRemoteException(
        'failed',
        capture.error ?? 'Failed to start screen capture',
      );
    }

    // Native capture can change the display topology (for example, privacy
    // mode switches from a physical monitor to its virtual display).
    displays = await host.listDisplays();
    final activeDisplay = capture.displayId != null
        ? _findDisplay(displays, capture.displayId!)
        : _matchDisplay(displays, selected) ??
              (displays.length == 1 ? displays.single : null);
    if (activeDisplay == null) {
      throw const LinkRemoteException(
        'display_changed',
        'The captured display is no longer available',
      );
    }

    if (_disposed ||
        myGeneration != _generation ||
        channel.isClosed ||
        peer.isClosed ||
        !_allowView) {
      throw const LinkRemoteException(
        'cancelled',
        'Remote screen session was superseded',
      );
    }

    final session = _ActiveScreenSession(
      service: this,
      host: host,
      peer: peer,
      deviceName: deviceName,
      channel: channel,
      displays: displays,
      activeDisplay: activeDisplay,
      initialWidth: capture.width,
      initialHeight: capture.height,
      rateController: rateController,
    );
    if (_virtualDisplayOwned) _virtualDisplayDisableFailures = 0;
    _activeSession = session;
    session.start();
    _syncBanner(session);
    _notify();
    // The initial status is sent only after the channel handshake completes.
    // Keep this work out of the handler so sendRaw cannot wait on its own
    // handshake; frames remain gated until status is written and a fresh IDR
    // is requested.
    session.startInitialStream();

    return {
      'ok': true,
      'codec': 'h264',
      'canControl': session.canControlNow,
      'activeDisplay': activeDisplay.id,
      'mode': rateController.mode.name,
      'width': capture.width > 0 ? capture.width : activeDisplay.width,
      'height': capture.height > 0 ? capture.height : activeDisplay.height,
      'displays': [for (final d in displays) d.toJson()],
      'permissions': perms.toJson(),
    };
    } on Object {
      final session = _activeSession;
      if (session?.channel == channel) {
        await session!.close();
      } else if (captureAttempted) {
        try {
          await _enqueueCaptureMutation(host.stopCapture);
        } on Object {
          // Preserve the original setup error; native teardown is best effort.
        }
      }
      if (activatedVddThisCall && _activeSession == null) {
        await _disableOwnedVirtualDisplayNow(host);
      }
      rethrow;
    }
  }

  /// Immediately terminates any active remote screen session, stops capture,
  /// and clears [activeBanner].
  Future<void> stopAll() async {
    _generation++;
    if (_disposed) return;
    await _closeActiveSession();
  }

  /// Terminates the active session if it belongs to [peerId].
  Future<void> stopForPeer(String peerId) async {
    if (_disposed) return;
    if (_activeSession?.peer.remote == peerId) {
      await stopAll();
    }
  }

  Future<void> _closeActiveSession() async {
    final session = _activeSession;
    if (session == null) {
      if (!_disposed && _activeBanner.value != null) {
        _activeBanner.value = null;
        _notify();
      }
      return;
    }
    await session.close();
  }

  void _syncBanner(_ActiveScreenSession session) {
    if (_disposed || !identical(_activeSession, session)) return;
    final next = RemoteScreenSessionBanner(
      deviceId: session.peer.remote,
      deviceName: session.deviceName,
      controlling: session.isControlling,
      displayName: session.activeDisplay.name,
    );
    if (_activeBanner.value != next) {
      _activeBanner.value = next;
    }
  }

  void _onSessionClosed(_ActiveScreenSession session) {
    if (!identical(_activeSession, session)) return;
    _activeSession = null;
    if (_activeBanner.value != null) {
      _activeBanner.value = null;
    }
    if (_virtualDisplayOwned) {
      _savedResolutions.clear();
    } else {
      final host = _host;
      if (host != null && _savedResolutions.isNotEmpty) {
        unawaited(_restoreSavedResolutions(host));
      }
    }
    _scheduleVirtualDisplayDisable();
    _notify();
  }

  Future<void> _restoreSavedResolutions(BaoScreenHost host) async {
    await _enqueueResolutionOperation(
      () => _restoreSavedResolutionsNow(host),
    );
  }

  Future<void> _restoreSavedResolutionsNow(BaoScreenHost host) async {
    if (_savedResolutions.isEmpty) return;
    final entries = Map<int, ({int width, int height, String? stableId})>.of(
      _savedResolutions,
    );
    for (final entry in entries.entries) {
      try {
        final displays = await host.listDisplays();
        final stableId = entry.value.stableId;
        if (stableId == null || stableId.isEmpty) continue;
        final matches = displays
            .where((display) => display.stableId == stableId)
            .toList();
        // A re-enumeration can change the temporary numeric id. Only restore
        // when the saved identity is still present exactly once; never apply
        // the old id to an unrelated monitor.
        if (matches.length != 1) continue;
        final targetId = matches.single.id;
        final restored = await host.setDisplayResolution(
          displayId: targetId,
          width: entry.value.width,
          height: entry.value.height,
        );
        if (restored && _savedResolutions[entry.key] == entry.value) {
          _savedResolutions.remove(entry.key);
        }
      } on Object {
        // Best-effort restore on teardown.
      }
    }
  }

  Future<List<ScreenDisplay>> _waitForDisplays(BaoScreenHost host) async {
    final watch = Stopwatch()..start();
    while (!_disposed && watch.elapsed < virtualDisplayReadyTimeout) {
      final displays = await host.listDisplays();
      if (displays.isNotEmpty) return displays;
      await Future<void>.delayed(virtualDisplayPollInterval);
    }
    return const [];
  }

  void _scheduleVirtualDisplayDisable() {
    if (!_virtualDisplayOwned || _disposed) return;
    _virtualDisplayDisableTimer?.cancel();
    _virtualDisplayDisableTimer = Timer(virtualDisplayIdleDisableDelay, () {
      _virtualDisplayDisableTimer = null;
      if (_disposed || _activeSession != null || !_virtualDisplayOwned) return;
      final host = _host;
      if (host != null) {
        unawaited(
          _enqueueChannelSetup<void>(() async {
            if (_disposed || _activeSession != null || !_virtualDisplayOwned) {
              return;
            }
            await _disableOwnedVirtualDisplayNow(host);
          }),
        );
      }
    });
  }

  Future<void> _disableOwnedVirtualDisplayNow(BaoScreenHost host) async {
    _virtualDisplayDisableTimer?.cancel();
    _virtualDisplayDisableTimer = null;
    if (!_virtualDisplayOwned) return;
    try {
      final result = await host.setVirtualDisplayEnabled(false);
      if (!_disposed) {
        if (result.ok) {
          _virtualDisplayOwned = false;
          _virtualDisplayDisableFailures = 0;
          _virtualDisplayError = null;
        } else {
          _virtualDisplayDisableFailures++;
          _virtualDisplayError = result.error ?? 'disable_failed';
        }
        unawaited(refreshVirtualDisplayStatus());
        _notify();
        if (!result.ok && _virtualDisplayDisableFailures < 3) {
          _scheduleVirtualDisplayDisable();
        }
      }
    } on Object catch (error) {
      if (!_disposed) {
        _virtualDisplayDisableFailures++;
        _virtualDisplayError = '$error';
        _notify();
        if (_virtualDisplayDisableFailures < 3) {
          _scheduleVirtualDisplayDisable();
        }
      }
    }
  }

  Future<void> _disableVirtualDisplayDuringDispose(
    BaoScreenHost host,
  ) async {
    for (var attempt = 0; attempt < 3; attempt++) {
      try {
        final result = await host.setVirtualDisplayEnabled(false);
        if (result.ok) return;
      } on Object {
        // Shutdown cleanup gets a few bounded retries before releasing host.
      }
      if (attempt < 2) {
        await Future<void>.delayed(const Duration(milliseconds: 250));
      }
    }
  }

  Future<T> _enqueueChannelSetup<T>(Future<T> Function() operation) {
    final previous = _channelSetupQueue;
    final done = Completer<void>();
    _channelSetupQueue = done.future;
    return (() async {
      await previous;
      try {
        return await operation();
      } finally {
        done.complete();
      }
    })();
  }

  Future<T> _enqueueResolutionOperation<T>(Future<T> Function() operation) {
    final previous = _resolutionQueue;
    final done = Completer<void>();
    _resolutionQueue = done.future;
    return (() async {
      await previous;
      try {
        return await operation();
      } finally {
        done.complete();
      }
    })();
  }

  Future<T> _enqueueCaptureMutation<T>(Future<T> Function() operation) {
    final previous = _captureMutationQueue;
    final done = Completer<void>();
    _captureMutationQueue = done.future;
    return (() async {
      await previous;
      try {
        return await operation();
      } finally {
        done.complete();
      }
    })();
  }

  void _notify() {
    if (!_disposed) notifyListeners();
  }

  static ScreenDisplay _pickDisplay(
    List<ScreenDisplay> displays,
    Object? requested,
  ) {
    int? targetId;
    if (requested is num) {
      targetId = requested.toInt();
    } else if (requested is String && requested != 'active') {
      targetId = int.tryParse(requested);
    }
    if (targetId != null) {
      for (final d in displays) {
        if (d.id == targetId) return d;
      }
    }
    for (final d in displays) {
      if (d.active) return d;
    }
    for (final d in displays) {
      if (d.primary) return d;
    }
    return displays.first;
  }


  static ScreenDisplay? _findDisplay(List<ScreenDisplay> displays, int id) {
    for (final display in displays) {
      if (display.id == id) return display;
    }
    return null;
  }

  static ScreenDisplay? _matchDisplay(
    List<ScreenDisplay> displays,
    ScreenDisplay previous,
  ) {
    final stableId = previous.stableId;
    if (stableId == null || stableId.isEmpty) return null;
    final matches = displays
        .where((display) => display.stableId == stableId)
        .toList();
    return matches.length == 1 ? matches.single : null;
  }

  static ScreenLinkPath _toScreenLinkPath(LinkPathKind kind) => switch (kind) {
    LinkPathKind.lan => ScreenLinkPath.lan,
    LinkPathKind.direct => ScreenLinkPath.direct,
    LinkPathKind.relay || LinkPathKind.none => ScreenLinkPath.relay,
  };

  static ScreenStreamConfig? _parseInitialConfigOverride(
    Map<String, Object?> params,
  ) {
    final maxWidth =
        (params['maxWidth'] as num?)?.toInt() ??
        (params['maxW'] as num?)?.toInt();
    final maxHeight =
        (params['maxHeight'] as num?)?.toInt() ??
        (params['maxH'] as num?)?.toInt();
    final fps = (params['fps'] as num?)?.toInt();
    final bitrateKbps = (params['bitrateKbps'] as num?)?.toInt();
    if (maxWidth == null &&
        maxHeight == null &&
        fps == null &&
        bitrateKbps == null) {
      return null;
    }
    return ScreenStreamConfig(
      maxWidth: maxWidth,
      maxHeight: maxHeight,
      fps: fps,
      bitrateKbps: bitrateKbps,
    );
  }

  @override
  void dispose() {
    if (_disposed) return;
    _disposed = true;
    _generation++;
    _virtualDisplayDisableTimer?.cancel();
    _virtualDisplayDisableTimer = null;
    final channelSetupQueue = _channelSetupQueue;
    final resolutionQueue = _resolutionQueue;
    final session = _activeSession;
    _activeSession = null;
    _activeBanner.value = null;
    final host = _host;
    if (host != null) {
      unawaited(() async {
        try {
          await channelSetupQueue;
          if (session != null) await session.close();
          await resolutionQueue;
          if (_virtualDisplayOwned) {
            await _disableVirtualDisplayDuringDispose(host);
          } else {
            await _restoreSavedResolutionsNow(host);
          }
        } finally {
          if (_ownsHost) await host.dispose();
        }
      }());
    } else if (session != null) {
      unawaited(session.close());
    }
    _activeBanner.dispose();
    super.dispose();
  }
}

class _ActiveScreenSession {
  static const _initialIdrRetryInterval = Duration(milliseconds: 250);
  // Windows privacy capture may still be bringing up the SYSTEM worker and
  // waiting for the first secure-desktop frame after startCapture returns.
  // Keep this watchdog longer than the native five-second prefetch window,
  // while still closing a genuinely stalled stream so the phone can reconnect.
  // The Windows secure worker can take about 13 seconds to attach, then up to
  // five seconds to prefetch its first frame. Allow time for encoding and the
  // phone's decode ACK too, while still bounding a stream that never starts.
  static const _maxInitialIdrRetries = 96;

  _ActiveScreenSession({
    required this.service,
    required this.host,
    required this.peer,
    required this.deviceName,
    required this.channel,
    required List<ScreenDisplay> displays,
    required this.activeDisplay,
    required int initialWidth,
    required int initialHeight,
    required this.rateController,
  }) : _displays = List<ScreenDisplay>.of(displays),
       _lastWidth = initialWidth,
       _lastHeight = initialHeight;

  final ScreenHostService service;
  final BaoScreenHost host;
  final LinkPeer peer;
  final String deviceName;
  final LinkChannel channel;
  final ScreenRateController rateController;

  List<ScreenDisplay> _displays;
  ScreenDisplay activeDisplay;

  StreamSubscription<EncodedVideoFrame>? _framesSub;
  StreamSubscription<Uint8List>? _incomingSub;
  StreamSubscription<LinkPath>? _pathsSub;
  StreamSubscription<bool>? _localInputSub;

  int _seq = 0;
  int _lastWidth;
  int _lastHeight;
  bool _idrRequestedWhileIdle = false;
  bool _localInputActive = false;
  bool _switchingDisplay = false;
  bool _awaitingCaptureIdr = true;
  bool _initialStatusSent = false;
  bool _startupStatusPending = false;
  bool _startupLockedStatus = false;
  Timer? _initialIdrRetryTimer;
  int _initialIdrRetryCount = 0;
  bool _initialIdrRequestInFlight = false;
  int? _initialFrameSeq;
  bool _initialFrameAcked = false;
  bool _closed = false;
  Future<void>? _closing;
  Future<void> _clientConfigQueue = Future<void>.value();

  /// Recent frame sequence numbers mapped to local monotonic send timestamps
  /// (milliseconds) for RTT calculation from `FrameAckPacket`.
  final Map<int, int> _sentAtMs = {};
  final Stopwatch _clock = Stopwatch()..start();

  bool get localInputActive => _localInputActive;

  bool get isClosed => _closed;

  bool get canControlNow =>
      service.allowView &&
      service.allowControl &&
      (service.permissions?.input ?? false);

  bool get isControlling =>
      rateController.mode == ScreenMode.control && canControlNow;

  void start() {
    _framesSub = host.frames.listen(
      _onFrame,
      onError: (Object _) {
        if (!_closed) unawaited(close());
      },
    );
    _incomingSub = channel.incoming.listen(
      _onIncoming,
      onError: (Object _) => unawaited(close()),
      onDone: () => unawaited(close()),
    );
    _pathsSub = peer.connection.paths.listen(_onPathChanged);
    _localInputSub = host.localInputYielding.listen(
      _onLocalInputYieldChanged,
      onError: (Object _) {},
    );
    unawaited(channel.done.then((_) => close()));
    unawaited(peer.done.then((_) => close()));
  }

  void startInitialStream() {
    unawaited(_startInitialStream());
  }

  Future<void> _startInitialStream() async {
    try {
      await sendInitialStatus();
      if (_closed) return;
      _startInitialIdrRetryWindow();
      final initialIdrRequested = await _requestInitialIdr();
      if (!initialIdrRequested) {
        await close();
        return;
      }
    } on Object {
      await close();
    }
  }

  void _startInitialIdrRetryWindow() {
    if (_closed) return;
    _initialIdrRetryTimer?.cancel();
    _initialIdrRetryCount = 0;
    _initialFrameSeq = null;
    _initialFrameAcked = false;
    _initialIdrRetryTimer = Timer.periodic(
      _initialIdrRetryInterval,
      (_) => _retryInitialIdrIfNeeded(),
    );
  }

  void _retryInitialIdrIfNeeded() {
    if (_closed || _initialFrameAcked) {
      _initialIdrRetryTimer?.cancel();
      _initialIdrRetryTimer = null;
      return;
    }
    if (_initialIdrRetryCount >= _maxInitialIdrRetries) {
      _initialIdrRetryTimer?.cancel();
      _initialIdrRetryTimer = null;
      // A stream that never produces a keyframe cannot recover by waiting
      // indefinitely. Close the dead session so the phone can reconnect and
      // run display discovery/capture setup again.
      if (!_closed) unawaited(close());
      return;
    }
    _initialIdrRetryCount++;
    if (_initialIdrRequestInFlight) return;
    unawaited(() async {
      if (!await _requestInitialIdr() && !_closed) {
        await close();
      }
    }());
  }

  Future<bool> _requestInitialIdr() async {
    if (_closed || _initialIdrRequestInFlight) return false;
    _initialIdrRequestInFlight = true;
    try {
      return await service._enqueueCaptureMutation(
        () async {
          if (_closed) return false;
          return host.updateCapture(forceIdr: true);
        },
      );
    } on Object {
      return false;
    } finally {
      _initialIdrRequestInFlight = false;
    }
  }

  void _onLocalInputYieldChanged(bool active) {
    if (_closed || _localInputActive == active) return;
    _localInputActive = active;
    sendStatus();
  }

  void onPermissionsOrPolicyChanged() {
    if (_closed) return;
    service._syncBanner(this);
    sendStatus();
  }

  void _onPathChanged(LinkPath path) {
    if (_closed) return;
    final nextPath = ScreenHostService._toScreenLinkPath(path.kind);
    if (nextPath == rateController.path) return;
    final adj = rateController.updatePath(nextPath);
    _applyRateAdjustment(adj);
  }

  void _onFrame(EncodedVideoFrame frame) {
    if (_closed || _switchingDisplay || !_initialStatusSent) return;
    if (_awaitingCaptureIdr) {
      if (!frame.isIdr) return;
      _awaitingCaptureIdr = false;
    }
    final decision = rateController.tryAcquireSendSlot(isIdr: frame.isIdr);
    if (decision != FrameSendDecision.send) {
      if (decision == FrameSendDecision.dropAwaitingIdr &&
          !rateController.isBusy &&
          !_idrRequestedWhileIdle) {
        _idrRequestedWhileIdle = true;
        unawaited(
          service._enqueueCaptureMutation(
            () => host.updateCapture(forceIdr: true),
          ),
        );
      }
      return;
    }

    _idrRequestedWhileIdle = false;
    final seq = ++_seq;
    _lastWidth = frame.width;
    _lastHeight = frame.height;
    _recordSentTimestamp(seq);

    final extraFlags = rateController.mode == ScreenMode.control
        ? EncodedVideoFrame.flagControlMode
        : 0;
    final packet = VideoFramePacket.fromEncodedFrame(
      seq: seq,
      displayId: activeDisplay.id,
      frame: frame,
      extraFlags: extraFlags,
    );
    final bytes = ScreenProtocol.encode(packet);
    if (_initialFrameSeq == null && frame.isIdr) {
      _initialFrameSeq = seq;
    }
    final sendWatch = Stopwatch()..start();

    unawaited(
      channel
          .sendRaw(bytes)
          .then(
            (_) {
              sendWatch.stop();
              if (_closed) return;
              final adj = rateController.onSendComplete(sendWatch.elapsed);
              if (adj != null) {
                _applyRateAdjustment(adj);
              }
            },
            onError: (Object _) {
              sendWatch.stop();
              if (_closed) return;
              rateController.onSendFailed();
              if (channel.isClosed) {
                unawaited(close());
              } else if (!rateController.isBusy && !_idrRequestedWhileIdle) {
                _idrRequestedWhileIdle = true;
                unawaited(
                  service._enqueueCaptureMutation(
                    () => host.updateCapture(forceIdr: true),
                  ),
                );
              }
            },
          ),
    );
  }

  void _recordSentTimestamp(int seq) {
    _sentAtMs[seq] = _clock.elapsedMilliseconds;
    if (_sentAtMs.length > 128) {
      _sentAtMs.remove(_sentAtMs.keys.first);
    }
  }

  void _onIncoming(Uint8List bytes) {
    if (_closed) return;
    final ScreenPacket packet;
    try {
      packet = ScreenProtocol.decode(bytes);
    } on FormatException {
      return;
    }

    switch (packet) {
      case InputEventPacket(:final event):
        if (canControlNow) {
          if (_localInputActive && !_isReleaseOnlyEvent(event)) {
            break;
          }
          unawaited(host.injectInput(event.toNativePayload()));
        }
      case StreamConfigPacket(:final config):
        unawaited(_queueCaptureChange(() => _applyClientConfig(config)));
      case FrameAckPacket(:final lastDecodedSeq):
        final sentAt = _sentAtMs.remove(lastDecodedSeq);
        final rttMs = sentAt == null
            ? null
            : (_clock.elapsedMilliseconds - sentAt).clamp(0, 60000);
        rateController.onAck(lastDecodedSeq: lastDecodedSeq, rttMs: rttMs);
        final initialSeq = _initialFrameSeq;
        if (!_initialFrameAcked && initialSeq != null &&
            lastDecodedSeq >= initialSeq) {
          _initialFrameAcked = true;
          _initialIdrRetryTimer?.cancel();
          _initialIdrRetryTimer = null;
        }
      case VideoFramePacket():
      case StatusJsonPacket():
        break;
    }
  }

  Future<void> _queueCaptureChange(Future<void> Function() change) {
    return _clientConfigQueue = _clientConfigQueue.then((_) => change()).catchError(
      (Object _) {
        if (!_closed) sendStatus();
      },
    );
  }

  Future<void> _applyClientConfig(ScreenStreamConfig config) async {
    if (_closed) return;

    ScreenDisplay? requestedDisplay;
    if (config.displayId case final requestedId?
        when requestedId != activeDisplay.id) {
      // The phone may still have a display list from before privacy, hotplug,
      // or recovery. Never silently select a different screen for a stale ID.
      _displays = await host.listDisplays();
      if (_closed) return;
      requestedDisplay = _findDisplay(_displays, requestedId);
      if (requestedDisplay == null) {
        sendStatus();
        return;
      }
    }

    final adj = rateController.applyClientConfig(config);
    final profile = adj.profile;
    if (requestedDisplay != null) {
      // A native privacy session can redirect capture to its virtual output.
      // startCapture reports that actual target; updateCapture only returns a
      // bool. Do not relabel old frames while waiting for the new target.
      if (!await _restartCapture(requestedDisplay)) {
        // Windows stops the current native capture before attempting a
        // display restart. If that restart fails, this session no longer has
        // a live stream to report; close it so the client reconnects through
        // the normal display discovery and recovery path.
        await close();
        return;
      }
    } else {
      final updated = await service._enqueueCaptureMutation(
        () => host.updateCapture(
          maxWidth: profile.maxWidth,
          maxHeight: profile.maxHeight,
          fps: profile.fps,
          bitrateKbps: profile.bitrateKbps,
          forceIdr: adj.forceIdr || config.forceIdr,
        ),
      );
      if (!updated) {
        if (!_closed) sendStatus();
        return;
      }
    }
    if (_closed) return;

    service._syncBanner(this);
    sendStatus();
  }

  /// Refreshes display metadata and restarts native capture after an OS
  /// resolution change so the encoder and mobile aspect ratio update cleanly.
  Future<bool> reloadAfterResolutionChange() async {
    var reloaded = false;
    await _queueCaptureChange(() async {
      reloaded = await _reloadAfterResolutionChange();
    });
    return reloaded;
  }

  Future<bool> _reloadAfterResolutionChange() async {
    if (_closed) return false;
    final refreshed = await host.listDisplays();
    if (_closed) return false;
    if (refreshed.isEmpty) {
      await close();
      return false;
    }
    _displays = refreshed;
    final matched = _matchDisplay(_displays, activeDisplay);
    if (matched == null) {
      await close();
      return false;
    }
    activeDisplay = matched;
    final restarted = await _restartCapture(activeDisplay);
    if (!restarted) {
      await close();
      return false;
    }
    if (_closed) return false;
    service._syncBanner(this);
    sendStatus();
    return true;
  }

  Future<bool> _restartCapture(ScreenDisplay requestedDisplay) async {
    if (_closed) return false;
    final profile = rateController.currentProfile;
    _switchingDisplay = true;
    try {
      final capture = await service._enqueueCaptureMutation(
        () => host.startCapture(
          displayId: requestedDisplay.id,
          maxWidth: profile.maxWidth,
          maxHeight: profile.maxHeight,
          fps: profile.fps,
          bitrateKbps: profile.bitrateKbps,
        ),
      );
      if (_closed || !capture.ok) return false;
      _displays = await host.listDisplays();
      if (_closed) return false;
      // An explicit native result must match exactly. A disappeared target
      // cannot be replaced with an arbitrary primary screen label.
      final actualDisplay = _findDisplay(
        _displays,
        capture.displayId ?? requestedDisplay.id,
      );
      if (actualDisplay == null) {
        await close();
        return false;
      }
      activeDisplay = actualDisplay;
      if (capture.width > 0) _lastWidth = capture.width;
      if (capture.height > 0) _lastHeight = capture.height;
      _awaitingCaptureIdr = true;
      _idrRequestedWhileIdle = false;
    } finally {
      _switchingDisplay = false;
    }
    // The first keyframe may have arrived while refreshing display metadata.
    // Resume with a fresh keyframe so the phone can decode the new stream.
    final idrRequested = await service._enqueueCaptureMutation(
      () => host.updateCapture(forceIdr: true),
    );
    return !_closed && idrRequested;
  }

  void _applyRateAdjustment(RateAdjustment adj) {
    if (_closed) return;
    final profile = adj.profile;
    unawaited(
      service._enqueueCaptureMutation(
        () => host.updateCapture(
          maxWidth: profile.maxWidth,
          maxHeight: profile.maxHeight,
          fps: profile.fps,
          bitrateKbps: profile.bitrateKbps,
          forceIdr: adj.forceIdr,
        ),
      ),
    );
  }

  Future<void> sendInitialStatus() async {
    if (_closed || channel.isClosed) {
      throw const LinkClosedException('closed before initial screen status');
    }
    await channel.sendRaw(_encodeStatus());
    _initialStatusSent = true;
    if (_startupStatusPending) {
      final locked = _startupLockedStatus;
      _startupStatusPending = false;
      _startupLockedStatus = false;
      sendStatus(locked: locked);
    }
  }

  void sendStatus({bool locked = false}) {
    if (_closed || channel.isClosed) return;
    if (!_initialStatusSent) {
      _startupStatusPending = true;
      _startupLockedStatus = locked;
      return;
    }
    unawaited(channel.sendRaw(_encodeStatus(locked: locked)).catchError((Object _) {}));
  }

  Uint8List _encodeStatus({bool locked = false}) {
    final status = ScreenHostStatus(
      displays: _displays,
      activeDisplay: activeDisplay.id,
      locked: locked,
      canControl: canControlNow,
      localInputActive: _localInputActive,
      mode: rateController.mode,
      stats: ScreenStreamStats(
        fps: rateController.currentProfile.fps.toDouble(),
        bitrateKbps: rateController.currentProfile.bitrateKbps,
        rttMs: rateController.lastRttMs,
        droppedFrames: rateController.droppedFrames,
        sentFrames: rateController.sentFrames,
        width: _lastWidth > 0 ? _lastWidth : activeDisplay.width,
        height: _lastHeight > 0 ? _lastHeight : activeDisplay.height,
      ),
    );
    return ScreenProtocol.encode(StatusJsonPacket(status: status));
  }

  Future<void> close() {
    if (_closing case final closing?) return closing;
    _closed = true;
    final future = () async {
      final framesSub = _framesSub;
      final incomingSub = _incomingSub;
      final pathsSub = _pathsSub;
      final localInputSub = _localInputSub;
      _framesSub = null;
      _incomingSub = null;
      _pathsSub = null;
      _localInputSub = null;
      _initialIdrRetryTimer?.cancel();
      _initialIdrRetryTimer = null;
      _localInputActive = false;
      unawaited(framesSub?.cancel());
      unawaited(incomingSub?.cancel());
      unawaited(pathsSub?.cancel());
      unawaited(localInputSub?.cancel());
      unawaited(channel.close());
      try {
        await service._enqueueCaptureMutation(host.stopCapture);
      } on Object {
        // Ignore teardown errors from native capture.
      }
      service._onSessionClosed(this);
    }();
    return _closing = future;
  }

  static bool _isReleaseOnlyEvent(ScreenInputEvent event) => switch (event) {
    KeyCodeEvent(:final down) => !down,
    _ => false,
  };

  static ScreenDisplay? _findDisplay(List<ScreenDisplay> displays, int id) {
    for (final d in displays) {
      if (d.id == id) return d;
    }
    return null;
  }

  static ScreenDisplay? _matchDisplay(
    List<ScreenDisplay> displays,
    ScreenDisplay previous,
  ) {
    final stableId = previous.stableId;
    if (stableId == null || stableId.isEmpty) return null;
    final matches = displays
        .where((display) => display.stableId == stableId)
        .toList();
    return matches.length == 1 ? matches.single : null;
  }
}
