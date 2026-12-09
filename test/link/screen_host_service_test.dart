import 'dart:async';
import 'dart:convert';
import 'dart:typed_data';

import 'package:bao_link/bao_link.dart';
import 'package:bao_screen/bao_screen.dart';
import 'package:baocode/link/link_host.dart';
import 'package:baocode/link/screen_host_service.dart';
import 'package:baocode/workspace/workspace.dart';
import 'package:flutter_test/flutter_test.dart';

import 'fake_link_platform.dart';

class _FakeBaoScreenHost extends BaoScreenHost {
  _FakeBaoScreenHost({
    this.permissions = const ScreenPermissions(
      screen: true,
      input: true,
      platform: 'macos',
    ),
  }) : super.base();

  ScreenPermissions permissions;
  List<ScreenDisplay> displays = const [
    ScreenDisplay(
      id: 0,
      name: 'Built-in Retina Display',
      width: 1512,
      height: 982,
      scale: 2.0,
      primary: true,
      stableId: 'display-builtin',
    ),
    ScreenDisplay(
      id: 1,
      name: 'Studio Display',
      width: 2560,
      height: 1440,
      scale: 2.0,
      x: 1512,
      active: true,
      stableId: 'display-studio',
    ),
  ];
  List<ScreenDisplay> Function(int callIndex)? listDisplaysCallback;
  String clipboardText = 'hello from desktop';

  final StreamController<EncodedVideoFrame> framesController =
      StreamController<EncodedVideoFrame>.broadcast();
  final StreamController<bool> localInputYieldController =
      StreamController<bool>.broadcast();

  final List<Map<String, Object?>> startCalls = [];
  ScreenCaptureResult? captureResult;
  Future<ScreenCaptureResult> Function(int displayId)? captureCallback;
  void Function()? onStartCapture;
  final List<Map<String, Object?>> updateCalls = [];
  final List<String> captureEvents = [];
  Future<bool> Function(Map<String, Object?> call)? updateCallback;
  bool updateResult = true;
  int listDisplaysCalls = 0;
  int stopCalls = 0;
  final List<Uint8List> injectedInputs = [];
  final List<ScreenPermissionKind> openedSettings = [];

  VirtualDisplayStatus virtualDisplayStatus = VirtualDisplayStatus.unsupported;
  Future<VirtualDisplayActionResult> Function(bool enabled)?
  virtualDisplayToggleResult;
  VirtualDisplayActionResult? virtualDisplayUninstallResult;
  final List<bool> virtualDisplayToggleCalls = [];
  final List<String> virtualDisplayInstallDirs = [];
  int virtualDisplayUninstallCalls = 0;
  void Function(bool enabled)? onSetVirtualDisplayEnabled;

  List<ScreenDisplayMode> displayModes = const [
    ScreenDisplayMode(width: 2560, height: 1440, refreshHz: 60, current: true),
    ScreenDisplayMode(width: 1920, height: 1080, refreshHz: 60),
    ScreenDisplayMode(width: 1366, height: 768, refreshHz: 60),
  ];
  final List<({int displayId, int width, int height})> setResolutionCalls = [];
  final List<String> controlGateTimeline = [];

  @override
  Future<void> setRemoteControlAllowed(bool allowed) async {
    controlGateTimeline.add("allow:$allowed");
  }
  bool setResolutionResult = true;
  bool Function(int displayId, int width, int height, int callIndex)?
  setResolutionCallback;
  Future<bool> Function(int displayId, int width, int height, int callIndex)?
  asyncSetResolutionCallback;

  @override
  Future<List<ScreenDisplayMode>> listDisplayModes(int displayId) async =>
      displayModes;

  @override
  Future<bool> setDisplayResolution({
    required int displayId,
    required int width,
    required int height,
  }) async {
    setResolutionCalls.add((
      displayId: displayId,
      width: width,
      height: height,
    ));
    if (asyncSetResolutionCallback case final callback?) {
      if (!await callback(
        displayId,
        width,
        height,
        setResolutionCalls.length,
      )) {
        return false;
      }
    } else if (setResolutionCallback case final callback?) {
      if (!callback(displayId, width, height, setResolutionCalls.length)) {
        return false;
      }
    } else if (!setResolutionResult) {
      return false;
    }
    displayModes = [
      for (final m in displayModes)
        ScreenDisplayMode(
          width: m.width,
          height: m.height,
          scale: m.scale,
          refreshHz: m.refreshHz,
          current: m.width == width && m.height == height,
        ),
    ];
    displays = [
      for (final d in displays)
        if (d.id == displayId) d.copyWith(width: width, height: height) else d,
    ];
    return true;
  }

  @override
  Future<VirtualDisplayStatus> getVirtualDisplayStatus() async =>
      virtualDisplayStatus;

  @override
  Future<VirtualDisplayActionResult> installVirtualDisplay({
    required String driverDir,
  }) async {
    virtualDisplayInstallDirs.add(driverDir);
    virtualDisplayStatus = const VirtualDisplayStatus(
      supported: true,
      installed: true,
      serviceRunning: true,
      enabled: false,
    );
    return const VirtualDisplayActionResult(ok: true);
  }

  @override
  Future<VirtualDisplayActionResult> uninstallVirtualDisplay() async {
    virtualDisplayUninstallCalls++;
    final result = virtualDisplayUninstallResult ??
        const VirtualDisplayActionResult(ok: true);
    if (!result.ok) return result;
    virtualDisplayStatus = const VirtualDisplayStatus(
      supported: true,
      installed: false,
      serviceRunning: false,
      enabled: false,
    );
    return result;
  }

  @override
  Future<VirtualDisplayActionResult> setVirtualDisplayEnabled(
    bool enabled,
  ) async {
    virtualDisplayToggleCalls.add(enabled);
    final result = await virtualDisplayToggleResult?.call(enabled) ??
        const VirtualDisplayActionResult(ok: true);
    if (!result.ok) return result;
    virtualDisplayStatus = VirtualDisplayStatus(
      supported: true,
      installed: virtualDisplayStatus.installed,
      serviceRunning: virtualDisplayStatus.serviceRunning,
      enabled: enabled,
    );
    onSetVirtualDisplayEnabled?.call(enabled);
    return result;
  }

  @override
  Stream<EncodedVideoFrame> get frames => framesController.stream;

  @override
  Stream<bool> get localInputYielding => localInputYieldController.stream;

  @override
  Future<ScreenPermissions> checkPermissions() async => permissions;

  @override
  Future<ScreenPermissions> requestPermissions({
    bool screen = true,
    bool input = false,
  }) async => permissions;

  @override
  Future<bool> openPermissionSettings(ScreenPermissionKind kind) async {
    openedSettings.add(kind);
    return true;
  }

  @override
  Future<List<ScreenDisplay>> listDisplays() async {
    listDisplaysCalls++;
    if (listDisplaysCallback case final callback?) {
      return callback(listDisplaysCalls);
    }
    return displays;
  }

  @override
  Future<ScreenCaptureResult> startCapture({
    required int displayId,
    required int maxWidth,
    required int maxHeight,
    required int fps,
    required int bitrateKbps,
  }) async {
    captureEvents.add('start');
    controlGateTimeline.add("startCapture:$displayId");
    startCalls.add({
      'displayId': displayId,
      'maxWidth': maxWidth,
      'maxHeight': maxHeight,
      'fps': fps,
      'bitrateKbps': bitrateKbps,
    });
    onStartCapture?.call();
    if (captureCallback case final callback?) return callback(displayId);
    return captureResult ??
        ScreenCaptureResult(ok: true, width: maxWidth, height: maxHeight);
  }

  @override
  Future<bool> updateCapture({
    int? displayId,
    int? maxWidth,
    int? maxHeight,
    int? fps,
    int? bitrateKbps,
    bool? forceIdr,
  }) async {
    final call = {
      'displayId': ?displayId,
      'maxWidth': ?maxWidth,
      'maxHeight': ?maxHeight,
      'fps': ?fps,
      'bitrateKbps': ?bitrateKbps,
      'forceIdr': ?forceIdr,
    };
    captureEvents.add('update-start');
    updateCalls.add(call);
    if (updateCallback case final callback?) {
      final result = await callback(call);
      captureEvents.add('update-end');
      return result;
    }
    return updateResult;
  }

  @override
  Future<void> stopCapture() async {
    captureEvents.add('stop');
    stopCalls++;
  }

  @override
  Future<bool> injectInput(Uint8List payload) async {
    injectedInputs.add(Uint8List.fromList(payload));
    return true;
  }

  @override
  Future<String?> readClipboard() async => clipboardText;

  @override
  Future<bool> writeClipboard(String text) async {
    clipboardText = text;
    return true;
  }

  @override
  Future<void> dispose() async {
    await framesController.close();
    await localInputYieldController.close();
  }
}

/// Wraps a [LinkConnection] so tests can pause `sendRaw` on server-accepted
/// streams to verify `maxInFlight = 1` backpressure without unbounded queueing.
class _GatedConnection implements LinkConnection {
  _GatedConnection(this._inner);

  final LinkConnection _inner;
  Completer<void>? rawSendGate;

  @override
  String get remote => _inner.remote;

  @override
  Future<LinkStream> open() => _inner.open();

  @override
  Stream<LinkStream> get incoming =>
      _inner.incoming.map((stream) => _GatedStream(stream, () => rawSendGate));

  @override
  Future<String> get closed => _inner.closed;

  @override
  bool get isClosed => _inner.isClosed;

  @override
  Future<LinkPath> path() => _inner.path();

  @override
  Stream<LinkPath> get paths => _inner.paths;

  @override
  void close([int code = 0]) => _inner.close(code);
}

class _GatedStream implements LinkStream {
  _GatedStream(this._inner, this._gate);

  final LinkStream _inner;
  final Completer<void>? Function() _gate;

  @override
  Stream<Uint8List> get messages => _inner.messages;

  @override
  Future<void> send(Uint8List message) => _inner.send(message);

  @override
  Future<void> sendRaw(Uint8List message) async {
    final gate = _gate();
    if (gate != null && !gate.isCompleted) {
      await gate.future;
    }
    await _inner.sendRaw(message);
  }

  @override
  Future<void> finish() => _inner.finish();

  @override
  void reset() => _inner.reset();
}

Future<(LinkPeer, LinkPeer, MemoryLinkConnection, MemoryLinkConnection)>
_peerPair({LinkPath path = const LinkPath(LinkPathKind.lan)}) async {
  final (clientConn, serverConn) = MemoryLinkConnection.pair(
    a: 'phone-1',
    b: 'desktop-1',
    path: path,
  );
  final acceptFuture = LinkPeer.accept(serverConn);
  final clientPeer = await LinkPeer.connect(clientConn);
  final serverPeer = await acceptFuture;
  return (clientPeer, serverPeer, clientConn, serverConn);
}

EncodedVideoFrame _frame({
  required bool idr,
  int width = 720,
  int height = 406,
  int tsMs = 100,
  List<int> nal = const [0, 0, 0, 1, 0x65, 1, 2, 3],
}) => EncodedVideoFrame(
  flags: idr
      ? (EncodedVideoFrame.flagIdr | EncodedVideoFrame.flagHasSpsPps)
      : 0,
  width: width,
  height: height,
  tsMs: tsMs,
  nalBytes: Uint8List.fromList(nal),
);

Future<(ScreenHostService, LinkChannel, List<ScreenPacket>)>
_openObservedScreenSession(
  _FakeBaoScreenHost host, {
  void Function(Object error)? onChannelError,
}) async {
  final service = ScreenHostService(host: host, resolutionSettleDelay: Duration.zero)
    ..configure(allowView: true, allowControl: true);
  addTearDown(() async {
    service.dispose();
    await host.dispose();
  });
  final (client, server, _, _) = await _peerPair();
  addTearDown(() async {
    await client.close();
    await server.close();
  });
  server.onChannel = (method, params, channel) =>
      service.handleChannel(server, 'Android phone', params, channel);
  final channel = await client.openChannel(LinkMethods.screenStream, {
    'mode': 'preview',
  });
  final received = <ScreenPacket>[];
  final sub = channel.incoming.listen(
    (bytes) => received.add(ScreenProtocol.decode(bytes)),
    onError: (Object error) => onChannelError?.call(error),
  );
  addTearDown(sub.cancel);
  await pumpEventQueue();
  return (service, channel, received);
}

Future<void> _selectDisplay(LinkChannel channel, int id) async {
  await channel.sendRaw(
    ScreenProtocol.encode(
      StreamConfigPacket(config: ScreenStreamConfig(displayId: id)),
    ),
  );
  await pumpEventQueue();
}

void main() {
  test('rejects screenStream when allowView is disabled', () async {
    final fakeHost = _FakeBaoScreenHost();
    final service = ScreenHostService(host: fakeHost);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });

    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);

    await expectLater(
      client.openChannel(LinkMethods.screenStream, {'mode': 'preview'}),
      throwsA(
        isA<LinkRemoteException>().having((e) => e.code, 'code', 'disabled'),
      ),
    );
    expect(fakeHost.startCalls, isEmpty);
    expect(service.activeBanner.value, isNull);
  });

  test('reports privacy recovery blocking capture through the channel handshake', () async {
    final host = _FakeBaoScreenHost()
      ..captureResult = const ScreenCaptureResult(
        ok: false,
        error: 'capture_denied_170',
      );
    final service = ScreenHostService(host: host)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });
    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Android phone', params, channel);

    await expectLater(
      client.openChannel(LinkMethods.screenStream, {'mode': 'preview'}),
      throwsA(
        isA<LinkRemoteException>()
            .having((error) => error.code, 'code', 'busy')
            .having(
              (error) => error.message,
              'message',
              allOf(contains('restoration'), contains('capture_denied_170')),
            ),
      ),
    );
    expect(host.stopCalls, 1);
    expect(service.isActive, isFalse);
    expect(service.activeBanner.value, isNull);
  });

  test('requests a fresh IDR after subscribing to the initial frame stream', () async {
    late final _FakeBaoScreenHost fakeHost;
    fakeHost = _FakeBaoScreenHost();
    fakeHost.onStartCapture = () {
      // The native worker can publish its first IDR before startCapture
      // returns. A broadcast stream drops this frame before Dart subscribes.
      fakeHost.framesController.add(_frame(idr: true, tsMs: 1));
    };
    fakeHost.updateCallback = (call) async {
      if (call['forceIdr'] == true) {
        expect(fakeHost.framesController.hasListener, isTrue);
        fakeHost.framesController.add(_frame(idr: true, tsMs: 2));
      }
      return true;
    };
    final service = ScreenHostService(host: fakeHost)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Android phone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    final received = <ScreenPacket>[];
    final sub = channel.incoming.listen(
      (bytes) => received.add(ScreenProtocol.decode(bytes)),
    );
    addTearDown(sub.cancel);
    await pumpEventQueue();

    expect(fakeHost.updateCalls, contains(containsPair('forceIdr', true)));
    expect(received.first, isA<StatusJsonPacket>());
    final videoFrames = received.whereType<VideoFramePacket>().toList();
    expect(videoFrames, hasLength(1));
    expect(videoFrames.single.isIdr, isTrue);
    expect(videoFrames.single.tsMs, 2);
  });

  test('retries the initial IDR until the phone acknowledges its first frame', () async {
    final fakeHost = _FakeBaoScreenHost();
    fakeHost.updateCallback = (call) async {
      if (call['forceIdr'] == true && fakeHost.updateCalls.length == 1) {
        fakeHost.framesController.add(_frame(idr: true, tsMs: 10));
      }
      return true;
    };
    final service = ScreenHostService(host: fakeHost)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Android phone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    final received = <ScreenPacket>[];
    final sub = channel.incoming.listen(
      (bytes) => received.add(ScreenProtocol.decode(bytes)),
    );
    addTearDown(sub.cancel);
    await pumpEventQueue();
    await Future<void>.delayed(const Duration(milliseconds: 300));

    final firstFrame = received.whereType<VideoFramePacket>().single;
    expect(fakeHost.updateCalls.length, greaterThanOrEqualTo(2));
    await channel.sendRaw(
      ScreenProtocol.encode(
        FrameAckPacket(lastDecodedSeq: firstFrame.seq, clientTsMs: 300),
      ),
    );
    final acknowledgedCallCount = fakeHost.updateCalls.length;
    await Future<void>.delayed(const Duration(milliseconds: 400));

    expect(fakeHost.updateCalls.length, acknowledgedCallCount);
  });

  test('keeps a slow secure-desktop startup alive until the phone ACKs IDR', () async {
    final fakeHost = _FakeBaoScreenHost();
    var startupFrameScheduled = false;
    Timer? startupFrameTimer;
    fakeHost.updateCallback = (call) async {
      if (call['forceIdr'] == true && !startupFrameScheduled) {
        startupFrameScheduled = true;
        // Model the native worker attaching and producing its first secure
        // desktop frame after the startup and prefetch delay. The test must
        // keep the channel open while no frame exists yet.
        startupFrameTimer = Timer(const Duration(seconds: 18), () {
          fakeHost.framesController.add(_frame(idr: true, tsMs: 11));
        });
      }
      return true;
    };
    addTearDown(() => startupFrameTimer?.cancel());
    final service = ScreenHostService(host: fakeHost)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Android phone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    final received = <ScreenPacket>[];
    final sub = channel.incoming.listen(
      (bytes) => received.add(ScreenProtocol.decode(bytes)),
    );
    addTearDown(sub.cancel);
    await pumpEventQueue();

    await Future<void>.delayed(const Duration(seconds: 17));
    expect(channel.isClosed, isFalse);
    expect(received.whereType<VideoFramePacket>(), isEmpty);
    await Future<void>.delayed(const Duration(seconds: 2));
    expect(channel.isClosed, isFalse);
    final firstFrame = received.whereType<VideoFramePacket>().single;
    await channel.sendRaw(
      ScreenProtocol.encode(
        FrameAckPacket(lastDecodedSeq: firstFrame.seq, clientTsMs: 300),
      ),
    );
    await pumpEventQueue();
    // Let a retry already in flight at ACK time drain before checking that the
    // periodic watchdog itself stopped.
    await Future<void>.delayed(const Duration(milliseconds: 300));
    final acknowledgedCallCount = fakeHost.updateCalls.length;
    await Future<void>.delayed(const Duration(milliseconds: 300));
    expect(fakeHost.updateCalls.length, acknowledgedCallCount);
  });

  test('closes when an initial IDR retry cannot update capture', () async {
    final fakeHost = _FakeBaoScreenHost();
    fakeHost.updateCallback = (_) async => fakeHost.updateCalls.length == 1;
    final service = ScreenHostService(host: fakeHost)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Android phone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    final sub = channel.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub.cancel);
    await channel.done.timeout(const Duration(seconds: 2));
    await pumpEventQueue();

    expect(fakeHost.updateCalls, hasLength(2));
    expect(fakeHost.stopCalls, 1);
    expect(service.isActive, isFalse);
  });

  test('closes a session that never produces an initial keyframe', () async {
    final fakeHost = _FakeBaoScreenHost();
    final service = ScreenHostService(host: fakeHost)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Android phone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    final sub = channel.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub.cancel);

    await channel.done.timeout(const Duration(seconds: 30));
    await service.stopAll();
    await pumpEventQueue();
    expect(fakeHost.updateCalls.length, greaterThanOrEqualTo(96));
    expect(fakeHost.stopCalls, 1);
    expect(service.isActive, isFalse);
  });

  test('closes promptly when the native frame stream reports an error', () async {
    final fakeHost = _FakeBaoScreenHost();
    final service = ScreenHostService(host: fakeHost)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Android phone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    final sub = channel.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub.cancel);
    await pumpEventQueue();

    fakeHost.framesController.addError(StateError('capture failed'));
    await channel.done.timeout(const Duration(seconds: 2));
    await pumpEventQueue();

    expect(fakeHost.stopCalls, 1);
    expect(service.isActive, isFalse);
  });

  test('skips an initial IDR retry queued before its session closes', () async {
    final fakeHost = _FakeBaoScreenHost();
    final service = ScreenHostService(host: fakeHost)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Android phone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    await pumpEventQueue();
    final updateStarted = Completer<void>();
    final finishUpdate = Completer<bool>();
    fakeHost.updateCallback = (_) {
      updateStarted.complete();
      return finishUpdate.future;
    };
    await channel.sendRaw(
      ScreenProtocol.encode(
        const StreamConfigPacket(
          config: ScreenStreamConfig(maxWidth: 800, maxHeight: 600),
        ),
      ),
    );
    await updateStarted.future.timeout(const Duration(seconds: 2));
    // The initial IDR timer now queues behind the pending configuration update.
    await Future<void>.delayed(const Duration(milliseconds: 300));
    final stop = service.stopAll();
    await pumpEventQueue();
    fakeHost.updateCallback = null;
    finishUpdate.complete(true);
    await stop;

    expect(fakeHost.updateCalls, hasLength(2));
    expect(fakeHost.stopCalls, 1);
    expect(service.isActive, isFalse);
  });

  test('rejects screenStream with permissionRequired when OS screen permission is missing', () async {
    final fakeHost = _FakeBaoScreenHost(
      permissions: const ScreenPermissions(
        screen: false,
        input: false,
        platform: 'macos',
      ),
    );
    final service = ScreenHostService(host: fakeHost)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });

    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);

    LinkRemoteException? caught;
    try {
      await client.openChannel(LinkMethods.screenStream, {'mode': 'preview'});
    } on LinkRemoteException catch (e) {
      caught = e;
    }
    expect(caught, isNotNull);
    expect(caught!.code, 'permissionRequired');
    final decoded = jsonDecode(caught.message) as Map<String, Object?>;
    expect(decoded['screen'], isFalse);
    expect(decoded['input'], isFalse);
    expect(decoded['platform'], 'macos');
    expect(fakeHost.startCalls, isEmpty);
  });

  test('picks active display, streams frames, and reconfigures preview -> control seamlessly', () async {
    final fakeHost = _FakeBaoScreenHost();
    final service = ScreenHostService(host: fakeHost)
      ..configure(allowView: true, allowControl: true);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });

    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Leo iPhone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
      'display': 'active',
    });
    expect(channel.handshake['ok'], isTrue);
    expect(channel.handshake['codec'], 'h264');
    expect(channel.handshake['canControl'], isTrue);
    expect(channel.handshake['activeDisplay'], 1); // Studio Display (active)

    // Banner shows viewing (preview mode), not controlling yet.
    expect(service.activeBanner.value?.deviceName, 'Leo iPhone');
    expect(service.activeBanner.value?.displayName, 'Studio Display');
    expect(service.activeBanner.value?.controlling, isFalse);

    final received = <ScreenPacket>[];
    final sub = channel.incoming.listen(
      (bytes) => received.add(ScreenProtocol.decode(bytes)),
    );
    addTearDown(sub.cancel);

    await pumpEventQueue();
    expect(received.whereType<StatusJsonPacket>(), hasLength(1));
    expect(
      received.whereType<StatusJsonPacket>().first.status.mode,
      ScreenMode.preview,
    );

    // Emit a preview video frame.
    fakeHost.framesController.add(_frame(idr: true, tsMs: 42));
    await pumpEventQueue();
    final videoPackets = received.whereType<VideoFramePacket>().toList();
    expect(videoPackets, hasLength(1));
    expect(videoPackets.first.displayId, 1);
    expect(videoPackets.first.isIdr, isTrue);
    expect(videoPackets.first.isControlMode, isFalse);

    // Seamlessly upgrade preview -> control and switch display to 0.
    await channel.sendRaw(
      ScreenProtocol.encode(
        const StreamConfigPacket(
          config: ScreenStreamConfig(
            mode: ScreenMode.control,
            displayId: 0,
            forceIdr: true,
          ),
        ),
      ),
    );
    await pumpEventQueue();

    expect(fakeHost.startCalls, hasLength(2));
    final lastStart = fakeHost.startCalls.last;
    expect(lastStart['displayId'], 0);
    expect(lastStart['maxWidth'], ScreenStreamProfile.controlLan.maxWidth);
    expect(lastStart['fps'], ScreenStreamProfile.controlLan.fps);

    expect(service.activeBanner.value?.controlling, isTrue);
    expect(service.activeBanner.value?.displayName, 'Built-in Retina Display');

    // Control-mode frame carries control flag and updated displayId.
    fakeHost.framesController.add(
      _frame(idr: true, width: 1920, height: 1200, tsMs: 84),
    );
    await pumpEventQueue();
    final controlFrame = received.whereType<VideoFramePacket>().last;
    expect(controlFrame.isControlMode, isTrue);
    expect(controlFrame.displayId, 0);

    // Updated StatusJsonPacket sent after reconfigure.
    final statuses = received.whereType<StatusJsonPacket>().toList();
    expect(statuses.length, greaterThanOrEqualTo(2));
    expect(statuses.last.status.mode, ScreenMode.control);
    expect(statuses.last.status.activeDisplay, 0);
  });

  test('switches three displays using confirmed native capture targets', () async {
    const virtualDisplay = ScreenDisplay(
      id: 3,
      name: 'Virtual Display',
      width: 800,
      height: 600,
    );
    final host = _FakeBaoScreenHost();
    host.displays = [...host.displays, virtualDisplay];
    host.captureCallback = (id) async {
      final display = host.displays.singleWhere((d) => d.id == id);
      return ScreenCaptureResult(
        ok: true,
        displayId: id,
        width: display.width,
        height: display.height,
      );
    };
    final (service, channel, received) = await _openObservedScreenSession(host);
    for (final id in [0, 3, 1]) {
      await _selectDisplay(channel, id);
      final display = host.displays.singleWhere((d) => d.id == id);
      final status = received.whereType<StatusJsonPacket>().last.status;
      expect(status.activeDisplay, id);
      expect(status.stats!.width, display.width);
      expect(status.stats!.height, display.height);
      expect(service.activeBanner.value?.displayName, display.name);
      host.framesController.add(
        _frame(idr: true, width: display.width, height: display.height),
      );
      await pumpEventQueue();
      final frame = received.whereType<VideoFramePacket>().last;
      expect(frame.displayId, id);
      expect(frame.width, display.width);
      expect(frame.height, display.height);
      await channel.sendRaw(
        ScreenProtocol.encode(
          FrameAckPacket(lastDecodedSeq: frame.seq, clientTsMs: 100),
        ),
      );
      await pumpEventQueue();
    }
    expect(host.startCalls.map((call) => call['displayId']), [1, 0, 3, 1]);
    expect(host.updateCalls.where((call) => call.containsKey('displayId')), isEmpty);
  });

  test('reports the actual native display after a redirected switch', () async {
    final host = _FakeBaoScreenHost();
    final (service, channel, received) = await _openObservedScreenSession(host);
    const redirected = ScreenDisplay(
      id: 7,
      name: 'Native Capture Display',
      width: 1920,
      height: 1080,
      primary: true,
    );
    host.captureCallback = (id) async {
      expect(id, 0);
      host.displays = [redirected];
      return const ScreenCaptureResult(
        ok: true,
        displayId: 7,
        width: 1280,
        height: 720,
      );
    };
    await _selectDisplay(channel, 0);
    final status = received.whereType<StatusJsonPacket>().last.status;
    expect(status.activeDisplay, 7);
    expect(status.displays, [redirected]);
    expect(status.stats!.width, 1280);
    expect(status.stats!.height, 720);
    expect(service.activeBanner.value?.displayName, redirected.name);
    host.framesController.add(_frame(idr: true, width: 1280, height: 720));
    await pumpEventQueue();
    expect(received.whereType<VideoFramePacket>().single.displayId, 7);
  });

  test('closes the session when native display switching fails', () async {
    final host = _FakeBaoScreenHost();
    final channelErrors = <Object>[];
    final (service, channel, received) = await _openObservedScreenSession(
      host,
      onChannelError: channelErrors.add,
    );
    host.captureCallback = (_) async =>
        const ScreenCaptureResult(ok: false, error: 'capture_unavailable');
    await _selectDisplay(channel, 0);
    expect(received.whereType<StatusJsonPacket>().last.status.activeDisplay, 1);
    await channel.done.timeout(const Duration(seconds: 2));
    expect(service.isActive, isFalse);
    expect(service.activeBanner.value, isNull);
    expect(host.stopCalls, 1);
    expect(channelErrors, hasLength(1));
    expect(channelErrors.single, isA<LinkClosedException>());
    host.framesController.add(_frame(idr: true));
    await pumpEventQueue();
    expect(received.whereType<VideoFramePacket>(), isEmpty);
  });

  test('refreshes and rejects removed or unknown display IDs before capture', () async {
    final host = _FakeBaoScreenHost();
    final (service, channel, received) = await _openObservedScreenSession(host);
    final before = host.listDisplaysCalls;
    host.displays = [host.displays.last];
    await _selectDisplay(channel, 0);
    await _selectDisplay(channel, 999);
    expect(host.listDisplaysCalls, greaterThanOrEqualTo(before + 2));
    expect(host.startCalls, hasLength(1));
    expect(received.whereType<StatusJsonPacket>().last.status.activeDisplay, 1);
    expect(service.activeBanner.value?.displayName, 'Studio Display');
  });

  test('rejects stale display IDs for resolution changes', () async {
    final host = _FakeBaoScreenHost();
    final service = ScreenHostService(host: host)
      ..configure(allowView: true, allowControl: true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });

    final result = await service.setDisplayResolution(
      displayId: 999,
      width: 1920,
      height: 1080,
    );

    expect(result['ok'], isFalse);
    expect(result['error'], 'display_changed');
    expect(host.setResolutionCalls, isEmpty);
  });

  test('rejects physical resolution changes without a stable monitor identity', () async {
    final host = _FakeBaoScreenHost()
      ..displays = const [
        ScreenDisplay(
          id: 0,
          name: 'Built-in Retina Display',
          width: 1512,
          height: 982,
          primary: true,
        ),
        ScreenDisplay(
          id: 1,
          name: 'Studio Display',
          width: 2560,
          height: 1440,
          x: 1512,
          active: true,
        ),
      ];
    final service = ScreenHostService(host: host)
      ..configure(allowView: true, allowControl: true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });

    final result = await service.setDisplayResolution(
      displayId: 1,
      width: 1920,
      height: 1080,
    );

    expect(result['ok'], isFalse);
    expect(result['error'], 'display_identity_unavailable');
    expect(host.setResolutionCalls, isEmpty);
  });

  test('serializes rapid switches and drops frames while the target is pending', () async {
    final host = _FakeBaoScreenHost();
    final (service, channel, received) = await _openObservedScreenSession(host);
    final pending = Completer<ScreenCaptureResult>();
    addTearDown(() {
      if (!pending.isCompleted) {
        pending.complete(const ScreenCaptureResult(ok: false));
      }
    });
    host.captureCallback = (id) async {
      if (id == 0) return pending.future;
      return const ScreenCaptureResult(
        ok: true,
        displayId: 1,
        width: 1280,
        height: 720,
      );
    };
    await _selectDisplay(channel, 0);
    await _selectDisplay(channel, 1);
    expect(host.startCalls.map((call) => call['displayId']), [1, 0]);
    expect(service.activeBanner.value?.displayName, 'Studio Display');
    host.framesController.add(_frame(idr: true));
    await pumpEventQueue();
    expect(received.whereType<VideoFramePacket>(), isEmpty);
    pending.complete(const ScreenCaptureResult(
      ok: true,
      displayId: 0,
      width: 1024,
      height: 664,
    ));
    await pumpEventQueue();
    expect(host.startCalls.map((call) => call['displayId']), [1, 0, 1]);
    expect(received.whereType<StatusJsonPacket>().last.status.activeDisplay, 1);
    // The encoder may have emitted its first keyframe before the switch reply.
    // Its dependent P frames must not reach the phone until a fresh IDR arrives.
    host.framesController.add(_frame(idr: false, width: 1280, height: 720));
    await pumpEventQueue();
    expect(received.whereType<VideoFramePacket>(), isEmpty);
    expect(host.updateCalls.any((call) => call['forceIdr'] == true), isTrue);
    host.framesController.add(_frame(idr: true, width: 1280, height: 720));
    await pumpEventQueue();
    final frame = received.whereType<VideoFramePacket>().single;
    expect(frame.displayId, 1);
    expect(frame.width, 1280);
    expect(frame.height, 720);
  });

  test('closes instead of labeling frames with an unlisted native display', () async {
    final host = _FakeBaoScreenHost();
    final errors = <Object>[];
    final (service, channel, received) = await _openObservedScreenSession(
      host,
      onChannelError: errors.add,
    );
    host.captureCallback = (_) async => const ScreenCaptureResult(
      ok: true,
      displayId: 7,
      width: 1280,
      height: 720,
    );
    await _selectDisplay(channel, 0);
    await pumpEventQueue();
    expect(channel.isClosed, isTrue);
    expect(errors.single, isA<LinkClosedException>());
    expect(service.activeBanner.value, isNull);
    expect(host.stopCalls, greaterThanOrEqualTo(1));
    expect(received.whereType<StatusJsonPacket>().every((packet) => packet.status.activeDisplay == 1), isTrue);
    host.framesController.add(_frame(idr: true));
    await pumpEventQueue();
    expect(received.whereType<VideoFramePacket>(), isEmpty);
  });

  test('queues a resolution restart behind a pending display switch', () async {
    final host = _FakeBaoScreenHost();
    final (service, channel, received) = await _openObservedScreenSession(host);
    final pending = Completer<ScreenCaptureResult>();
    addTearDown(() {
      if (!pending.isCompleted) {
        pending.complete(const ScreenCaptureResult(ok: false));
      }
    });
    host.captureCallback = (id) async {
      if (host.startCalls.length == 2) return pending.future;
      final display = host.displays.singleWhere((d) => d.id == id);
      return ScreenCaptureResult(
        ok: true,
        displayId: id,
        width: display.width,
        height: display.height,
      );
    };
    await _selectDisplay(channel, 0);
    var resolutionCompleted = false;
    final resolution = service.setDisplayResolution(
      displayId: 1,
      width: 1920,
      height: 1080,
    ).then((result) {
      resolutionCompleted = true;
      return result;
    });
    await pumpEventQueue();
    expect(host.setResolutionCalls, [(displayId: 1, width: 1920, height: 1080)]);
    expect(host.startCalls.map((call) => call['displayId']), [1, 0]);
    expect(resolutionCompleted, isFalse);
    host.framesController.add(_frame(idr: true));
    await pumpEventQueue();
    expect(received.whereType<VideoFramePacket>(), isEmpty);
    pending.complete(const ScreenCaptureResult(
      ok: true,
      displayId: 0,
      width: 1512,
      height: 982,
    ));
    expect((await resolution)['ok'], isTrue);
    await pumpEventQueue();
    expect(host.startCalls.skip(1).every((call) => call['displayId'] == 0), isTrue);
    expect(received.whereType<StatusJsonPacket>().last.status.activeDisplay, 0);
    host.framesController.add(_frame(idr: true, width: 1512, height: 982));
    await pumpEventQueue();
    expect(received.whereType<VideoFramePacket>().single.displayId, 0);
    expect(service.activeBanner.value?.displayName, 'Built-in Retina Display');
  });

  for (final actualDisplayId in <int?>[7, null]) {
    test(
      'refreshes capture display metadata after native topology changes '
      '(native displayId: $actualDisplayId)',
      () async {
        const privacyDisplay = ScreenDisplay(
          id: 7,
          name: 'Privacy Display',
          width: 1920,
          height: 1080,
          primary: true,
        );
        final fakeHost = _FakeBaoScreenHost()
          ..captureResult = ScreenCaptureResult(
            ok: true,
            width: 1280,
            height: 720,
            displayId: actualDisplayId,
          );
        fakeHost.onStartCapture = () {
          fakeHost.displays = [
            privacyDisplay,
            // A native-reported display takes precedence even when the old
            // requested display remains in the refreshed list.
            if (actualDisplayId != null) fakeHost.displays.last,
          ];
        };
        final service = ScreenHostService(host: fakeHost)
          ..configure(allowView: true, allowControl: true);
        addTearDown(() async {
          service.dispose();
          await fakeHost.dispose();
        });

        final (client, server, _, _) = await _peerPair();
        addTearDown(() async {
          await client.close();
          await server.close();
        });
        server.onChannel = (method, params, channel) =>
            service.handleChannel(server, 'iPhone', params, channel);

        final channel = await client.openChannel(LinkMethods.screenStream, {
          'mode': 'preview',
        });
        expect(fakeHost.startCalls.single['displayId'], 1);
        expect(channel.handshake['activeDisplay'], 7);
        expect(channel.handshake['width'], 1280);
        expect(channel.handshake['height'], 720);
        expect(
          (channel.handshake['displays'] as List).first,
          privacyDisplay.toJson(),
        );
        expect(service.activeBanner.value?.displayName, 'Privacy Display');

        final received = <ScreenPacket>[];
        final sub = channel.incoming.listen(
          (bytes) => received.add(ScreenProtocol.decode(bytes)),
        );
        addTearDown(sub.cancel);
        await pumpEventQueue();
        final status = received.whereType<StatusJsonPacket>().single.status;
        expect(status.activeDisplay, 7);
        expect(status.displays.first, privacyDisplay);
        expect(status.stats!.width, 1280);
        expect(status.stats!.height, 720);

        fakeHost.framesController.add(_frame(idr: true, tsMs: 42));
        await pumpEventQueue();
        expect(received.whereType<VideoFramePacket>().single.displayId, 7);
      },
    );
  }

  test(
    'blocks input when allowControl=false and injects when allowed',
    () async {
      final fakeHost = _FakeBaoScreenHost();
      final service = ScreenHostService(host: fakeHost)
        ..configure(allowView: true, allowControl: false);
      addTearDown(() async {
        service.dispose();
        await fakeHost.dispose();
      });

      final (client, server, _, _) = await _peerPair();
      addTearDown(() async {
        await client.close();
        await server.close();
      });

      server.onChannel = (method, params, channel) =>
          service.handleChannel(server, 'iPhone', params, channel);

      final channel = await client.openChannel(LinkMethods.screenStream, {
        'mode': 'control',
      });
      expect(channel.handshake['canControl'], isFalse);
      expect(service.activeBanner.value?.controlling, isFalse);

      const click = PointerButtonEvent(
        displayId: 1,
        button: ScreenPointerButton.left,
        down: true,
        x: 0.5,
        y: 0.5,
      );
      await channel.sendRaw(
        ScreenProtocol.encode(const InputEventPacket(event: click)),
      );
      await pumpEventQueue();
      expect(fakeHost.injectedInputs, isEmpty);

      // Enable control dynamically -> banner updates & input is now injected.
      service.setAllowControl(true);
      await pumpEventQueue();
      expect(service.activeBanner.value?.controlling, isTrue);

      const textEvent = UnicodeTextEvent(text: '你好');
      await channel.sendRaw(
        ScreenProtocol.encode(const InputEventPacket(event: textEvent)),
      );
      await pumpEventQueue();
      expect(fakeHost.injectedInputs, hasLength(1));
      expect(fakeHost.injectedInputs.single, textEvent.toNativePayload());

      // Disable control dynamically -> subsequent inputs blocked again.
      service.setAllowControl(false);
      await pumpEventQueue();
      expect(service.activeBanner.value?.controlling, isFalse);

      await channel.sendRaw(
        ScreenProtocol.encode(const InputEventPacket(event: click)),
      );
      await pumpEventQueue();
      expect(fakeHost.injectedInputs, hasLength(1));
    },
  );

  test(
    'stopAll disconnects cleanly, stops capture, and clears banner',
    () async {
      final fakeHost = _FakeBaoScreenHost();
      final service = ScreenHostService(host: fakeHost)..setAllowView(true);
      addTearDown(() async {
        service.dispose();
        await fakeHost.dispose();
      });

      final (client, server, _, _) = await _peerPair();
      addTearDown(() async {
        await client.close();
        await server.close();
      });

      server.onChannel = (method, params, channel) =>
          service.handleChannel(server, 'iPhone', params, channel);

      final channel = await client.openChannel(LinkMethods.screenStream, {
        'mode': 'preview',
      });
      final sub = channel.incoming.listen((_) {}, onError: (Object _) {});
      addTearDown(sub.cancel);
      expect(service.isActive, isTrue);
      expect(service.capability().viewing, isTrue);
      expect(service.activeBanner.value, isNotNull);

      await service.stopAll();
      await channel.done.timeout(const Duration(seconds: 2));

      expect(channel.isClosed, isTrue);
      expect(fakeHost.stopCalls, 1);
      expect(service.isActive, isFalse);
      expect(service.capability().viewing, isFalse);
      expect(service.activeBanner.value, isNull);
    },
  );

  test('single active stream owner replaces previous viewer cleanly', () async {
    final fakeHost = _FakeBaoScreenHost();
    final service = ScreenHostService(host: fakeHost)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await fakeHost.dispose();
    });

    final (client1, server1, _, _) = await _peerPair();
    final (client2, server2, _, _) = await _peerPair();
    addTearDown(() async {
      await client1.close();
      await server1.close();
      await client2.close();
      await server2.close();
    });

    server1.onChannel = (method, params, channel) =>
        service.handleChannel(server1, 'Phone 1', params, channel);
    server2.onChannel = (method, params, channel) =>
        service.handleChannel(server2, 'Phone 2', params, channel);

    final ch1 = await client1.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    final sub1 = ch1.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub1.cancel);
    expect(service.activeBanner.value?.deviceName, 'Phone 1');

    final ch2 = await client2.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    final sub2 = ch2.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub2.cancel);

    await ch1.done.timeout(const Duration(seconds: 2));
    expect(ch1.isClosed, isTrue);
    expect(ch2.isClosed, isFalse);
    expect(fakeHost.stopCalls, 1);
    expect(fakeHost.startCalls, hasLength(2));
    expect(service.activeBanner.value?.deviceName, 'Phone 2');
  });

  test('serializes overlapping screen setup and keeps only the newest viewer', () async {
    final host = _FakeBaoScreenHost();
    final service = ScreenHostService(host: host)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });

    final (client1, server1, _, _) = await _peerPair();
    final (client2, server2, _, _) = await _peerPair();
    addTearDown(() async {
      await client1.close();
      await server1.close();
      await client2.close();
      await server2.close();
    });

    final firstCapture = Completer<ScreenCaptureResult>();
    host.captureCallback = (id) async {
      if (host.startCalls.length == 1) return firstCapture.future;
      final display = host.displays.singleWhere((display) => display.id == id);
      return ScreenCaptureResult(
        ok: true,
        displayId: id,
        width: display.width,
        height: display.height,
      );
    };
    server1.onChannel = (method, params, channel) =>
        service.handleChannel(server1, 'Phone 1', params, channel);
    server2.onChannel = (method, params, channel) =>
        service.handleChannel(server2, 'Phone 2', params, channel);

    final firstOpen = client1.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    await pumpEventQueue();
    expect(host.startCalls, hasLength(1));

    final secondOpen = client2.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    await pumpEventQueue();
    expect(host.startCalls, hasLength(1));

    firstCapture.complete(const ScreenCaptureResult(
      ok: true,
      displayId: 1,
      width: 1280,
      height: 720,
    ));
    await expectLater(firstOpen, throwsA(isA<LinkRemoteException>()));
    final secondChannel = await secondOpen;

    expect(host.startCalls, hasLength(2));
    expect(host.stopCalls, 1);
    expect(service.activeBanner.value?.deviceName, 'Phone 2');
    await secondChannel.close();
  });

  test('uninstall rechecks for a session created while it waits in setup queue', () async {
    final host = _FakeBaoScreenHost()
      ..virtualDisplayStatus = const VirtualDisplayStatus(
        supported: true,
        installed: true,
        serviceRunning: true,
        enabled: false,
      );
    final service = ScreenHostService(host: host)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });

    final captureGate = Completer<ScreenCaptureResult>();
    host.captureCallback = (_) => captureGate.future;
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Phone', params, channel);

    final channelFuture = client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    await pumpEventQueue();
    expect(host.startCalls, hasLength(1));

    final uninstallFuture = service.uninstallVirtualDisplay();
    await pumpEventQueue();
    expect(host.virtualDisplayUninstallCalls, 0);

    captureGate.complete(const ScreenCaptureResult(
      ok: true,
      displayId: 1,
      width: 1280,
      height: 720,
    ));
    final channel = await channelFuture;
    final uninstall = await uninstallFuture;

    expect(uninstall.ok, isFalse);
    expect(uninstall.error, 'screen_active');
    expect(host.virtualDisplayUninstallCalls, 0);
    expect(service.isActive, isTrue);
    await channel.close();
  });

  test('waits for capture updates before stopping and reconnecting', () async {
    final host = _FakeBaoScreenHost();
    final service = ScreenHostService(host: host)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });

    final (client1, server1, _, _) = await _peerPair();
    final (client2, server2, _, _) = await _peerPair();
    addTearDown(() async {
      await client1.close();
      await server1.close();
      await client2.close();
      await server2.close();
    });
    server1.onChannel = (method, params, channel) =>
        service.handleChannel(server1, 'Phone 1', params, channel);
    server2.onChannel = (method, params, channel) =>
        service.handleChannel(server2, 'Phone 2', params, channel);

    final firstChannel = await client1.openChannel(
      LinkMethods.screenStream,
      {'mode': 'preview'},
    );
    // The handshake can finish before the initial status and IDR request.
    // Drain startup before blocking a client configuration update below.
    await pumpEventQueue();
    expect(host.updateCalls.single, {'forceIdr': true});
    final updateStarted = Completer<void>();
    final finishUpdate = Completer<bool>();
    host.updateCallback = (call) {
      expect(call['maxWidth'], 800);
      expect(call['maxHeight'], 600);
      updateStarted.complete();
      return finishUpdate.future;
    };
    await firstChannel.sendRaw(
      ScreenProtocol.encode(
        const StreamConfigPacket(
          config: ScreenStreamConfig(maxWidth: 800, maxHeight: 600),
        ),
      ),
    );
    await updateStarted.future.timeout(const Duration(seconds: 2));

    final secondOpen = client2.openChannel(
      LinkMethods.screenStream,
      {'mode': 'preview'},
    );
    await pumpEventQueue();
    expect(host.captureEvents, ['start', 'update-start', 'update-start']);

    host.updateCallback = null;
    finishUpdate.complete(true);
    final secondChannel = await secondOpen;
    await pumpEventQueue();

    expect(host.captureEvents, [
      'start',
      'update-start',
      'update-start',
      'update-end',
      'stop',
      'start',
      'update-start',
    ]);
    expect(service.activeBanner.value?.deviceName, 'Phone 2');
    await secondChannel.close();
  });

  test('rejects a capture result whose display disappeared during startup', () async {
    final host = _FakeBaoScreenHost()
      ..captureCallback = (id) async => const ScreenCaptureResult(
        ok: true,
        displayId: 999,
        width: 1920,
        height: 1080,
      );
    final service = ScreenHostService(host: host)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });
    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Phone', params, channel);

    await expectLater(
      client.openChannel(LinkMethods.screenStream, {'mode': 'preview'}),
      throwsA(
        isA<LinkRemoteException>().having(
          (error) => error.code,
          'code',
          'display_changed',
        ),
      ),
    );

    expect(host.stopCalls, 1);
    expect(service.activeBanner.value, isNull);
  });

  test('closes the session when a requested display restart fails', () async {
    final host = _FakeBaoScreenHost();
    host.captureCallback = (id) async {
      if (host.startCalls.length == 2) {
        return const ScreenCaptureResult(
          ok: false,
          error: 'capture_restart_failed',
        );
      }
      return ScreenCaptureResult(
        ok: true,
        displayId: id,
        width: 1920,
        height: 1080,
      );
    };
    final service = ScreenHostService(host: host)..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });
    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'Phone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    final incomingSub = channel.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(incomingSub.cancel);
    await channel.sendRaw(
      ScreenProtocol.encode(
        const StreamConfigPacket(
          config: ScreenStreamConfig(displayId: 0),
        ),
      ),
    );
    await channel.done.timeout(const Duration(seconds: 2));

    expect(host.startCalls.map((call) => call['displayId']), [1, 0]);
    expect(host.stopCalls, 1);
    expect(channel.isClosed, isTrue);
    expect(service.isActive, isFalse);
    expect(service.activeBanner.value, isNull);
  });

  test(
    'adapts bitrate/fps dynamically when connection path switches lan -> relay',
    () async {
      final fakeHost = _FakeBaoScreenHost();
      final service = ScreenHostService(host: fakeHost)..setAllowView(true);
      addTearDown(() async {
        service.dispose();
        await fakeHost.dispose();
      });

      final (client, server, clientConn, _) = await _peerPair(
        path: const LinkPath(LinkPathKind.lan),
      );
      addTearDown(() async {
        await client.close();
        await server.close();
      });

      server.onChannel = (method, params, channel) =>
          service.handleChannel(server, 'iPhone', params, channel);

      await client.openChannel(LinkMethods.screenStream, {'mode': 'control'});
      expect(fakeHost.startCalls.single['bitrateKbps'], 6000);
      expect(fakeHost.startCalls.single['fps'], 60);

      await pumpEventQueue();
      clientConn.setPath(const LinkPath(LinkPathKind.relay));
      await pumpEventQueue();

      expect(fakeHost.updateCalls, isNotEmpty);
      expect(fakeHost.updateCalls.last['bitrateKbps'], 1500);
      expect(fakeHost.updateCalls.last['fps'], 24);
    },
  );

  test(
    'backpressure drops busy frames and recovers via IDR without stalling',
    () async {
      final fakeHost = _FakeBaoScreenHost();
      final service = ScreenHostService(host: fakeHost)..setAllowView(true);
      addTearDown(() async {
        service.dispose();
        await fakeHost.dispose();
      });

      final (clientConn, serverRawConn) = MemoryLinkConnection.pair(
        a: 'phone-1',
        b: 'desktop-1',
      );
      final gatedServerConn = _GatedConnection(serverRawConn);
      final acceptFuture = LinkPeer.accept(gatedServerConn);
      final client = await LinkPeer.connect(clientConn);
      final server = await acceptFuture;
      addTearDown(() async {
        await client.close();
        await server.close();
      });

      server.onChannel = (method, params, channel) =>
          service.handleChannel(server, 'iPhone', params, channel);

      final channel = await client.openChannel(LinkMethods.screenStream, {
        'mode': 'preview',
      });

      final received = <ScreenPacket>[];
      final sub = channel.incoming.listen(
        (bytes) => received.add(ScreenProtocol.decode(bytes)),
      );
      addTearDown(sub.cancel);
      await pumpEventQueue(); // Drain initial StatusJsonPacket.

      // Hold the sendRaw gate so frame 1 stays in flight.
      final gate = Completer<void>();
      gatedServerConn.rawSendGate = gate;

      fakeHost.framesController.add(_frame(idr: true, tsMs: 1));
      // These 3 P-frames arrive while frame 1 is still in flight -> dropped!
      fakeHost.framesController.add(_frame(idr: false, tsMs: 2));
      fakeHost.framesController.add(_frame(idr: false, tsMs: 3));
      fakeHost.framesController.add(_frame(idr: false, tsMs: 4));
      await pumpEventQueue();

      expect(received.whereType<VideoFramePacket>(), isEmpty);

      // Release gate -> frame 1 finishes and triggers forceIdr recovery.
      gatedServerConn.rawSendGate = null;
      gate.complete();
      await pumpEventQueue();

      expect(received.whereType<VideoFramePacket>(), hasLength(1));
      expect(received.whereType<VideoFramePacket>().first.tsMs, 1);
      expect(
        fakeHost.updateCalls.any((call) => call['forceIdr'] == true),
        isTrue,
      );

      // Non-IDR frame while awaiting IDR is dropped.
      fakeHost.framesController.add(_frame(idr: false, tsMs: 5));
      await pumpEventQueue();
      expect(received.whereType<VideoFramePacket>(), hasLength(1));

      // Fresh IDR frame resumes stream cleanly.
      fakeHost.framesController.add(_frame(idr: true, tsMs: 6));
      await pumpEventQueue();
      final videos = received.whereType<VideoFramePacket>().toList();
      expect(videos, hasLength(2));
      expect(videos.last.tsMs, 6);
    },
  );

  test('LinkHost persists toggles, broadcasts LinkState.screen, and handles screen RPCs', () async {
    final platform = FakeLinkPlatform();
    final fakeScreen = _FakeBaoScreenHost();
    final screenService = ScreenHostService(host: fakeScreen);
    final host = LinkHost(
      workspace: Workspace.mock(),
      platform: platform,
      screenHost: screenService,
    );
    addTearDown(() async {
      host.dispose();
      screenService.dispose();
      await fakeScreen.dispose();
    });

    await host.load();
    expect(host.allowScreenView, isFalse);
    expect(host.allowScreenControl, isFalse);

    // Pair a phone.
    final offer = (await host.beginPairing())!;
    final phone = LinkIdentity.generate();
    final conn = await platform.phone(phone).connect(offer.address);
    final peer = await LinkPeer.connect(conn);
    addTearDown(peer.close);
    await peer.call(LinkMethods.hello, {
      'name': 'Test iPhone',
      'system': 'iOS 26',
      'token': encodeKey(offer.token),
    });
    await peer.call(LinkMethods.confirm);

    // Initial state reports screen disabled.
    final initialState = LinkState.fromJson(
      (await peer.call(LinkMethods.state))! as Map<String, Object?>,
    );
    expect(initialState.screen?.enabled, isFalse);
    expect(initialState.screen?.canControl, isFalse);

    // Enabling allowScreenControl while allowScreenView is false stays false.
    host.setAllowScreenControl(true);
    expect(host.allowScreenControl, isFalse);

    // Listen for state broadcast when toggles change.
    final stateEvents = <LinkState>[];
    final eventSub = peer.events.listen((event) {
      if (event.name == LinkEvents.state &&
          event.data is Map<String, Object?>) {
        stateEvents.add(
          LinkState.fromJson(event.data! as Map<String, Object?>),
        );
      }
    });
    addTearDown(eventSub.cancel);

    host.setAllowScreenView(true);
    await Future<void>.delayed(const Duration(milliseconds: 220));
    expect(host.allowScreenView, isTrue);
    expect(platform.kept['allowScreenView'], isTrue);
    expect(stateEvents, isNotEmpty);
    expect(stateEvents.last.screen?.enabled, isTrue);
    expect(stateEvents.last.screen?.canControl, isFalse);

    // Screen status RPC works.
    final status =
        (await peer.call(LinkMethods.screenStatus))! as Map<String, Object?>;
    expect(status['enabled'], isTrue);
    expect(status['canControl'], isFalse);
    expect(status['displays'], hasLength(2));

    // Clipboard read works when view is allowed; write rejected until control is enabled.
    final read =
        (await peer.call(LinkMethods.screenClipboardRead))!
            as Map<String, Object?>;
    expect(read['text'], 'hello from desktop');

    await expectLater(
      peer.call(LinkMethods.screenClipboardWrite, {'text': 'from phone'}),
      throwsA(
        isA<LinkRemoteException>().having((e) => e.code, 'code', 'disabled'),
      ),
    );

    // Enable control -> writeClipboard + paste injects Shortcut.paste!
    host.setAllowScreenControl(true);
    await pumpEventQueue();
    expect(host.allowScreenControl, isTrue);
    expect(platform.kept['allowScreenControl'], isTrue);

    final wrote =
        (await peer.call(LinkMethods.screenClipboardWrite, {
              'text': 'pasted from phone',
              'paste': true,
            }))!
            as Map<String, Object?>;
    expect(wrote['ok'], isTrue);
    expect(fakeScreen.clipboardText, 'pasted from phone');
    expect(fakeScreen.injectedInputs, hasLength(1));
    expect(
      ScreenInputEvent.fromNativePayload(fakeScreen.injectedInputs.single),
      const ShortcutEvent(shortcut: ScreenShortcut.paste),
    );

    // Reloading a second LinkHost restores persisted toggles.
    final reloadedService = ScreenHostService(host: fakeScreen);
    final reloaded = LinkHost(
      workspace: Workspace.mock(),
      platform: platform,
      screenHost: reloadedService,
    );
    addTearDown(() {
      reloaded.dispose();
      reloadedService.dispose();
    });
    await reloaded.load();
    expect(reloaded.allowScreenView, isTrue);
    expect(reloaded.allowScreenControl, isTrue);
  });

  test('local-first input yield suppresses remote input, keeps key-up, and notifies client', () async {
    final host = _FakeBaoScreenHost();
    final service = ScreenHostService(host: host);
    service.configure(allowView: true, allowControl: true);
    final (clientPeer, serverPeer, _, _) = await _peerPair();
    addTearDown(() async {
      await clientPeer.close();
      await serverPeer.close();
      service.dispose();
      await host.dispose();
    });

    serverPeer.onChannel = (method, params, channel) =>
        service.handleChannel(serverPeer, 'iPhone', params, channel);

    final clientChannel = await clientPeer.openChannel(
      LinkMethods.screenStream,
      {'mode': 'control'},
    );
    addTearDown(clientChannel.close);

    final statuses = <ScreenHostStatus>[];
    final statusSub = clientChannel.incoming.listen((bytes) {
      final packet = ScreenProtocol.decode(bytes);
      if (packet is StatusJsonPacket) {
        statuses.add(packet.status);
      }
    });
    addTearDown(statusSub.cancel);
    await pumpEventQueue();
    expect(statuses, isNotEmpty);
    expect(statuses.last.localInputActive, isFalse);

    // Local user starts operating mouse/keyboard -> yield begins.
    host.localInputYieldController.add(true);
    await pumpEventQueue();
    expect(statuses.last.localInputActive, isTrue);

    // Active pointer move, click, and key-down are suppressed.
    await clientChannel.sendRaw(
      ScreenProtocol.encode(
        const InputEventPacket(
          event: PointerMoveRelEvent(displayId: 1, dx: 0.1, dy: 0.05),
        ),
      ),
    );
    await clientChannel.sendRaw(
      ScreenProtocol.encode(
        const InputEventPacket(
          event: PointerButtonEvent(
            displayId: 1,
            button: ScreenPointerButton.left,
            down: true,
            x: -1,
            y: -1,
          ),
        ),
      ),
    );
    await clientChannel.sendRaw(
      ScreenProtocol.encode(
        const InputEventPacket(
          event: KeyCodeEvent(hidUsage: HidKeys.escape, down: true),
        ),
      ),
    );
    // Key-up is still forwarded so held remote keys never stick.
    await clientChannel.sendRaw(
      ScreenProtocol.encode(
        const InputEventPacket(
          event: KeyCodeEvent(hidUsage: HidKeys.escape, down: false),
        ),
      ),
    );
    await pumpEventQueue();

    expect(host.injectedInputs, hasLength(1));
    expect(
      ScreenInputEvent.fromNativePayload(host.injectedInputs.single),
      const KeyCodeEvent(hidUsage: HidKeys.escape, down: false),
    );

    // Local user goes idle -> yield ends and remote input resumes.
    host.localInputYieldController.add(false);
    await pumpEventQueue();
    expect(statuses.last.localInputActive, isFalse);

    await clientChannel.sendRaw(
      ScreenProtocol.encode(
        const InputEventPacket(
          event: PointerMoveRelEvent(displayId: 1, dx: 0.05, dy: 0.02),
        ),
      ),
    );
    await pumpEventQueue();
    expect(host.injectedInputs, hasLength(2));
  });

  test(
    'throws noDisplay when headless and virtual display is unavailable',
    () async {
      final host = _FakeBaoScreenHost()..displays = const [];
      final service = ScreenHostService(host: host)..setAllowView(true);
      addTearDown(() async {
        service.dispose();
        await host.dispose();
      });

      final (client, server, _, _) = await _peerPair();
      addTearDown(() async {
        await client.close();
        await server.close();
      });

      server.onChannel = (method, params, channel) =>
          service.handleChannel(server, 'iPhone', params, channel);

      await expectLater(
        client.openChannel(LinkMethods.screenStream, {'mode': 'preview'}),
        throwsA(
          isA<LinkRemoteException>().having((e) => e.code, 'code', 'noDisplay'),
        ),
      );
      expect(host.virtualDisplayToggleCalls, isEmpty);
    },
  );

  test('auto-enables virtual display when headless and disables after session ends', () async {
    final host = _FakeBaoScreenHost()
      ..displays = const []
      ..virtualDisplayStatus = const VirtualDisplayStatus(
        supported: true,
        installed: true,
        serviceRunning: true,
        enabled: false,
      );
    host.onSetVirtualDisplayEnabled = (enabled) {
      host.displays = enabled
          ? const [
              ScreenDisplay(
                id: 9,
                name: 'Generic Monitor (VDD by MTT)',
                width: 1920,
                height: 1080,
                primary: true,
                active: true,
              ),
            ]
          : const [];
    };

    final service = ScreenHostService(
      host: host,
      virtualDisplayPollInterval: const Duration(milliseconds: 5),
      virtualDisplayReadyTimeout: const Duration(milliseconds: 200),
      virtualDisplayIdleDisableDelay: const Duration(milliseconds: 20),
    )..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });

    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'control',
    });
    expect(host.virtualDisplayToggleCalls, [true]);
    expect(service.virtualDisplayOwned, isTrue);
    expect(host.startCalls.single['displayId'], 9);

    // Closing the session schedules automatic disable after idle delay.
    await channel.close();
    await Future<void>.delayed(const Duration(milliseconds: 60));

    expect(host.virtualDisplayToggleCalls, [true, false]);
    expect(service.virtualDisplayOwned, isFalse);
  });

  test('retries owned virtual display cleanup after a failed disable', () async {
    final host = _FakeBaoScreenHost()
      ..displays = const []
      ..virtualDisplayStatus = const VirtualDisplayStatus(
        supported: true,
        installed: true,
        serviceRunning: true,
        enabled: false,
      );
    var disableAttempts = 0;
    host.virtualDisplayToggleResult = (enabled) async {
      if (!enabled && ++disableAttempts == 1) {
        return const VirtualDisplayActionResult(
          ok: false,
          error: 'disable_failed',
        );
      }
      return const VirtualDisplayActionResult(ok: true);
    };
    host.onSetVirtualDisplayEnabled = (enabled) {
      host.displays = enabled
          ? const [
              ScreenDisplay(
                id: 9,
                name: 'Generic Monitor (VDD by MTT)',
                width: 1920,
                height: 1080,
                primary: true,
                active: true,
              ),
            ]
          : const [];
    };

    final service = ScreenHostService(
      host: host,
      virtualDisplayPollInterval: const Duration(milliseconds: 5),
      virtualDisplayReadyTimeout: const Duration(milliseconds: 200),
      virtualDisplayIdleDisableDelay: const Duration(milliseconds: 10),
    )..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'preview',
    });
    await channel.close();
    await Future<void>.delayed(const Duration(milliseconds: 80));

    expect(host.virtualDisplayToggleCalls, [true, false, false]);
    expect(service.virtualDisplayOwned, isFalse);
  });

  test('waits for an in-flight VDD disable before opening the next session', () async {
    final host = _FakeBaoScreenHost()
      ..displays = const []
      ..virtualDisplayStatus = const VirtualDisplayStatus(
        supported: true,
        installed: true,
        serviceRunning: true,
        enabled: false,
      );
    final disableStarted = Completer<void>();
    final finishDisable = Completer<void>();
    var gatedDisable = false;
    host.virtualDisplayToggleResult = (enabled) async {
      if (!enabled && !gatedDisable) {
        gatedDisable = true;
        disableStarted.complete();
        await finishDisable.future;
      }
      return const VirtualDisplayActionResult(ok: true);
    };
    host.onSetVirtualDisplayEnabled = (enabled) {
      host.displays = enabled
          ? const [
              ScreenDisplay(
                id: 9,
                name: 'Generic Monitor (VDD by MTT)',
                width: 1920,
                height: 1080,
                primary: true,
                active: true,
              ),
            ]
          : const [];
    };

    final service = ScreenHostService(
      host: host,
      virtualDisplayPollInterval: const Duration(milliseconds: 5),
      virtualDisplayReadyTimeout: const Duration(milliseconds: 200),
      virtualDisplayIdleDisableDelay: Duration.zero,
    )..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });

    final (client1, server1, _, _) = await _peerPair();
    final (client2, server2, _, _) = await _peerPair();
    addTearDown(() async {
      await client1.close();
      await server1.close();
      await client2.close();
      await server2.close();
    });
    server1.onChannel = (method, params, channel) =>
        service.handleChannel(server1, 'Phone 1', params, channel);
    server2.onChannel = (method, params, channel) =>
        service.handleChannel(server2, 'Phone 2', params, channel);

    final firstChannel = await client1.openChannel(
      LinkMethods.screenStream,
      {'mode': 'preview'},
    );
    await firstChannel.close();
    await disableStarted.future.timeout(const Duration(seconds: 2));

    final secondOpen = client2.openChannel(
      LinkMethods.screenStream,
      {'mode': 'preview'},
    );
    await pumpEventQueue();
    expect(host.startCalls, hasLength(1));

    finishDisable.complete();
    final secondChannel = await secondOpen;
    expect(host.virtualDisplayToggleCalls, [true, false, true]);
    expect(host.startCalls, hasLength(2));
    expect(service.activeBanner.value?.deviceName, 'Phone 2');
    await secondChannel.close();
  });

  test('dispose stops capture before retrying owned virtual display cleanup', () async {
    final host = _FakeBaoScreenHost()
      ..displays = const []
      ..virtualDisplayStatus = const VirtualDisplayStatus(
        supported: true,
        installed: true,
        serviceRunning: true,
        enabled: false,
      );
    var disableAttempts = 0;
    final stopCallsAtDisable = <int>[];
    host.virtualDisplayToggleResult = (enabled) async {
      if (!enabled) {
        stopCallsAtDisable.add(host.stopCalls);
        if (++disableAttempts == 1) {
          return const VirtualDisplayActionResult(
            ok: false,
            error: 'disable_failed',
          );
        }
      }
      return const VirtualDisplayActionResult(ok: true);
    };
    host.onSetVirtualDisplayEnabled = (enabled) {
      host.displays = enabled
          ? const [
              ScreenDisplay(
                id: 9,
                name: 'Generic Monitor (VDD by MTT)',
                width: 1920,
                height: 1080,
                primary: true,
                active: true,
              ),
            ]
          : const [];
    };

    final service = ScreenHostService(
      host: host,
      virtualDisplayPollInterval: const Duration(milliseconds: 5),
      virtualDisplayReadyTimeout: const Duration(milliseconds: 200),
    )..setAllowView(true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);

    await client.openChannel(LinkMethods.screenStream, {'mode': 'preview'});
    service.dispose();
    await Future<void>.delayed(const Duration(milliseconds: 600));

    expect(host.virtualDisplayToggleCalls, [true, false, false]);
    expect(stopCallsAtDisable, [1, 1]);
  });

  test(
    'does not touch virtual display when a physical monitor is already present',
    () async {
      final host = _FakeBaoScreenHost()
        ..virtualDisplayStatus = const VirtualDisplayStatus(
          supported: true,
          installed: true,
          serviceRunning: true,
          enabled: false,
        );
      final service = ScreenHostService(
        host: host,
        virtualDisplayIdleDisableDelay: const Duration(milliseconds: 10),
      )..setAllowView(true);
      addTearDown(() async {
        service.dispose();
        await host.dispose();
      });

      final (client, server, _, _) = await _peerPair();
      addTearDown(() async {
        await client.close();
        await server.close();
      });

      server.onChannel = (method, params, channel) =>
          service.handleChannel(server, 'iPhone', params, channel);

      final channel = await client.openChannel(LinkMethods.screenStream, {
        'mode': 'preview',
      });
      await channel.close();
      await Future<void>.delayed(const Duration(milliseconds: 40));

      expect(host.virtualDisplayToggleCalls, isEmpty);
      expect(service.virtualDisplayOwned, isFalse);
    },
  );

  test('lists and switches physical display resolution, restarting capture and '
      'restoring original resolution when session closes', () async {
    final host = _FakeBaoScreenHost();
    final service = ScreenHostService(
      host: host,
      resolutionSettleDelay: Duration.zero,
    )..configure(allowView: true, allowControl: true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });

    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });

    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'control',
    });
    final sub = channel.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub.cancel);

    final modesResp = await service.listDisplayModes();
    expect(modesResp['displayId'], 1);
    final modes = modesResp['modes'] as List<Object?>;
    expect(modes, hasLength(3));

    // Switch from 2560x1440 to 1920x1080, then to 1366x768.
    final res1 = await service.setDisplayResolution(width: 1920, height: 1080);
    expect(res1['ok'], isTrue);
    expect(host.startCalls, hasLength(2));

    final res2 = await service.setDisplayResolution(width: 1366, height: 768);
    expect(res2['ok'], isTrue);
    expect(host.startCalls, hasLength(3));

    // Closing the session restores the ORIGINAL 2560x1440 (not 1920x1080).
    await channel.close();
    await pumpEventQueue();

    expect(host.setResolutionCalls, [
      (displayId: 1, width: 1920, height: 1080),
      (displayId: 1, width: 1366, height: 768),
      (displayId: 1, width: 2560, height: 1440),
    ]);
  });

  test('restores resolution to the same monitor after numeric display IDs change', () async {
    final host = _FakeBaoScreenHost();
    final originalDisplays = host.displays;
    final reorderedDisplays = [
      originalDisplays[0].copyWith(id: 4),
      originalDisplays[1].copyWith(id: 7),
    ];
    host.listDisplaysCallback = (callIndex) =>
        callIndex >= 5 ? reorderedDisplays : originalDisplays;
    final service = ScreenHostService(
      host: host,
      resolutionSettleDelay: Duration.zero,
    )..configure(allowView: true, allowControl: true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });
    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'control',
    });
    final sub = channel.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub.cancel);

    final result = await service.setDisplayResolution(
      width: 1920,
      height: 1080,
    );
    expect(result['ok'], isTrue);
    expect(host.startCalls.last['displayId'], 7);

    await channel.close();
    await pumpEventQueue();
    expect(host.setResolutionCalls.last, (
      displayId: 7,
      width: 2560,
      height: 1440,
    ));
  });

  test('ambiguous monitor identity closes capture and preserves resolution restore', () async {
    final host = _FakeBaoScreenHost();
    final originalDisplays = host.displays;
    final reorderedDisplays = [
      originalDisplays[0].copyWith(id: 4),
      originalDisplays[1].copyWith(id: 7),
    ];
    final ambiguousDisplays = [
      originalDisplays[0].copyWith(id: 4),
      originalDisplays[1].copyWith(id: 7),
      originalDisplays[1].copyWith(id: 8, name: 'Duplicate Studio Display'),
    ];
    host.listDisplaysCallback = (callIndex) =>
        callIndex >= 5 ? ambiguousDisplays : originalDisplays;
    final service = ScreenHostService(
      host: host,
      resolutionSettleDelay: Duration.zero,
    )..configure(allowView: true, allowControl: true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });
    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);

    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'control',
    });
    final sub = channel.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub.cancel);

    final result = await service.setDisplayResolution(
      width: 1920,
      height: 1080,
    );
    await pumpEventQueue();
    expect(result['ok'], isFalse);
    expect(host.startCalls, hasLength(1));
    expect(channel.isClosed, isTrue);
    expect(host.setResolutionCalls, hasLength(1));

    // The pending original mode survives an ambiguous lookup and can be
    // applied once the same stable monitor appears uniquely again.
    host.listDisplaysCallback = (_) => reorderedDisplays;
    service.dispose();
    await pumpEventQueue();
    expect(host.setResolutionCalls.last, (
      displayId: 7,
      width: 2560,
      height: 1440,
    ));
  });

  test('reports resolution restart failure and closes the dead capture session', () async {
    final host = _FakeBaoScreenHost();
    final service = ScreenHostService(
      host: host,
      resolutionSettleDelay: Duration.zero,
    )..configure(allowView: true, allowControl: true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });
    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);
    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'control',
    });
    final sub = channel.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub.cancel);
    host.captureCallback = (id) async {
      if (host.startCalls.length == 2) {
        return const ScreenCaptureResult(
          ok: false,
          error: 'capture_restart_failed',
        );
      }
      return const ScreenCaptureResult(
        ok: true,
        displayId: 1,
        width: 1920,
        height: 1080,
      );
    };

    final result = await service.setDisplayResolution(
      displayId: 1,
      width: 1920,
      height: 1080,
    );
    await pumpEventQueue();

    expect(result['ok'], isFalse);
    expect(result['error'], 'capture_restart_failed');
    expect(channel.isClosed, isTrue);
    expect(host.setResolutionCalls, [
      (displayId: 1, width: 1920, height: 1080),
      (displayId: 1, width: 2560, height: 1440),
    ]);
  });

  test('keeps original resolution snapshot when teardown restore fails', () async {
    final host = _FakeBaoScreenHost();
    final service = ScreenHostService(
      host: host,
      resolutionSettleDelay: Duration.zero,
    )..configure(allowView: true, allowControl: true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });
    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);
    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'control',
    });
    final sub = channel.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub.cancel);
    host.setResolutionCallback = (displayId, width, height, callIndex) =>
        callIndex != 2;

    final result = await service.setDisplayResolution(
      displayId: 1,
      width: 1920,
      height: 1080,
    );
    expect(result['ok'], isTrue);
    await channel.close();
    await pumpEventQueue();
    expect(host.setResolutionCalls, hasLength(2));

    host.setResolutionCallback = null;
    service.dispose();
    await pumpEventQueue();
    expect(host.setResolutionCalls.last, (
      displayId: 1,
      width: 2560,
      height: 1440,
    ));
  });

  test('restores original resolution after an in-flight remote change completes', () async {
    final host = _FakeBaoScreenHost();
    final service = ScreenHostService(
      host: host,
      resolutionSettleDelay: Duration.zero,
    )..configure(allowView: true, allowControl: true);
    addTearDown(() async {
      service.dispose();
      await host.dispose();
    });
    final (client, server, _, _) = await _peerPair();
    addTearDown(() async {
      await client.close();
      await server.close();
    });
    server.onChannel = (method, params, channel) =>
        service.handleChannel(server, 'iPhone', params, channel);
    final channel = await client.openChannel(LinkMethods.screenStream, {
      'mode': 'control',
    });
    final sub = channel.incoming.listen((_) {}, onError: (Object _) {});
    addTearDown(sub.cancel);

    final changeStarted = Completer<void>();
    final finishChange = Completer<bool>();
    host.asyncSetResolutionCallback = (displayId, width, height, callIndex) {
      if (callIndex == 1) {
        changeStarted.complete();
        return finishChange.future;
      }
      return Future.value(true);
    };
    final change = service.setDisplayResolution(
      displayId: 1,
      width: 1920,
      height: 1080,
    );
    await changeStarted.future;

    await channel.close();
    finishChange.complete(true);
    expect((await change)['ok'], isTrue);
    await pumpEventQueue();

    expect(host.setResolutionCalls, [
      (displayId: 1, width: 1920, height: 1080),
      (displayId: 1, width: 2560, height: 1440),
    ]);
    expect(
      host.displayModes.singleWhere((mode) => mode.current).width,
      2560,
    );
  });

  test(
    'falls back to active display and refreshes display list when opening stream with a removed display ID',
    () async {
      final host = _FakeBaoScreenHost();
      final service = ScreenHostService(host: host)
        ..configure(allowView: true, allowControl: true);
      addTearDown(() async {
        service.dispose();
        await host.dispose();
      });
      final (client, server, _, _) = await _peerPair();
      addTearDown(() async {
        await client.close();
        await server.close();
      });
      server.onChannel = (method, params, channel) =>
          service.handleChannel(server, 'Android', params, channel);
      final channel = await client.openChannel(LinkMethods.screenStream, {
        'mode': 'preview',
        'displayId': 3,
      });
      final received = <ScreenPacket>[];
      final gotStatus = Completer<void>();
      final sub = channel.incoming.listen((bytes) {
        final packet = ScreenProtocol.decode(bytes);
        received.add(packet);
        if (packet is StatusJsonPacket && !gotStatus.isCompleted) {
          gotStatus.complete();
        }
      }, onError: (Object _) {});
      addTearDown(() async {
        await sub.cancel();
        await channel.close();
      });

      await gotStatus.future;
      expect(host.startCalls, hasLength(1));
      expect(host.startCalls.single['displayId'], 1);
      final status = received.whereType<StatusJsonPacket>().single.status;
      expect(status.activeDisplay, 1);
      expect(status.displays, hasLength(2));
      expect(service.activeBanner.value?.displayName, "Studio Display");
    },
  );

  test(
    "enforces setRemoteControlAllowed gate before capture across control, view-only, and missing input permission",
    () async {
      final host = _FakeBaoScreenHost();
      final service = ScreenHostService(host: host)
        ..configure(allowView: true, allowControl: true);
      addTearDown(() async {
        service.dispose();
        await host.dispose();
      });
      final (client, server, _, _) = await _peerPair();
      addTearDown(() async {
        await client.close();
        await server.close();
      });
      server.onChannel = (method, params, channel) =>
          service.handleChannel(server, "Android", params, channel);

      host.controlGateTimeline.clear();
      final ch1 = await client.openChannel(LinkMethods.screenStream, {
        "mode": "control",
      });
      final s1 = ch1.incoming.listen((_) {}, onError: (Object _) {});
      expect(
        host.controlGateTimeline,
        containsAllInOrder(["allow:true", "startCapture:1"]),
      );
      await s1.cancel();
      await ch1.close();
      await pumpEventQueue();

      host.controlGateTimeline.clear();
      service.setAllowControl(false);
      await pumpEventQueue();
      expect(host.controlGateTimeline, contains("allow:false"));

      host.controlGateTimeline.clear();
      final ch2 = await client.openChannel(LinkMethods.screenStream, {
        "mode": "control",
      });
      final s2 = ch2.incoming.listen((_) {}, onError: (Object _) {});
      expect(
        host.controlGateTimeline,
        containsAllInOrder(["allow:false", "startCapture:1"]),
      );
      await s2.cancel();
      await ch2.close();
      await pumpEventQueue();

      service.setAllowControl(true);
      host.permissions = const ScreenPermissions(
        screen: true,
        input: false,
        platform: "windows",
      );
      host.controlGateTimeline.clear();
      final ch3 = await client.openChannel(LinkMethods.screenStream, {
        "mode": "control",
      });
      final s3 = ch3.incoming.listen((_) {}, onError: (Object _) {});
      expect(
        host.controlGateTimeline,
        containsAllInOrder(["allow:false", "startCapture:1"]),
      );
      await s3.cancel();
      await ch3.close();
    },
  );

  test(
    "survives 6 rapid mobile connect-switch-disconnect cycles with stale 3rd display IDs and dual landscape-portrait monitors",
    () async {
      final host = _FakeBaoScreenHost()
        ..displays = const [
          ScreenDisplay(
            id: 1,
            name: "VG27AQL5A",
            width: 2560,
            height: 1440,
            primary: true,
            active: true,
            stableId: "MONITOR_AUS2719",
          ),
          ScreenDisplay(
            id: 2,
            name: "S24e-20",
            width: 1080,
            height: 1920,
            x: -1080,
            y: 208,
            stableId: "MONITOR_LEN62AE",
          ),
        ];
      final service = ScreenHostService(host: host)
        ..configure(allowView: true, allowControl: true);
      addTearDown(() async {
        service.dispose();
        await host.dispose();
      });
      final (client, server, _, _) = await _peerPair();
      addTearDown(() async {
        await client.close();
        await server.close();
      });
      server.onChannel = (method, params, channel) =>
          service.handleChannel(server, "Android", params, channel);

      final requestedIds = <Object?>[3, "3", 0, 2, 99, null];
      for (var cycle = 0; cycle < requestedIds.length; cycle++) {
        final req = requestedIds[cycle];
        final ch = await client.openChannel(LinkMethods.screenStream, {
          "mode": cycle.isEven ? "control" : "preview",
          "displayId": ?req,
        });
        final statuses = <ScreenHostStatus>[];
        final firstStatus = Completer<void>();
        final sub = ch.incoming.listen((bytes) {
          final pkt = ScreenProtocol.decode(bytes);
          if (pkt is StatusJsonPacket) {
            statuses.add(pkt.status);
            if (!firstStatus.isCompleted) firstStatus.complete();
          }
        }, onError: (Object _) {});
        await firstStatus.future;
        final expectedInitialId = req == 2 ? 2 : 1;
        expect(statuses.first.activeDisplay, expectedInitialId);
        expect(statuses.first.displays, hasLength(2));

        if (cycle == 0) {
          await ch.sendRaw(
            ScreenProtocol.encode(
              const StreamConfigPacket(config: ScreenStreamConfig(displayId: 2)),
            ),
          );
          await pumpEventQueue();
          expect(statuses.last.activeDisplay, 2);
          expect(service.activeBanner.value?.displayName, "S24e-20");

          final beforeStaleCount = statuses.length;
          await ch.sendRaw(
            ScreenProtocol.encode(
              const StreamConfigPacket(config: ScreenStreamConfig(displayId: 3)),
            ),
          );
          await pumpEventQueue();
          expect(statuses.length, greaterThan(beforeStaleCount));
          expect(statuses.last.activeDisplay, 2);
          expect(statuses.last.displays, hasLength(2));
        }

        await sub.cancel();
        await ch.close();
        await pumpEventQueue();
      }

      expect(service.isActive, isFalse);
      expect(service.activeBanner.value, isNull);
    },
  );
}
