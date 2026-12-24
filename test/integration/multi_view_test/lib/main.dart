// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Toyota Connected North America

// Multi-monitor single-engine integration test app for ivi-homescreen.
//
// One Flutter engine renders to N views (one per output). The proof that a
// SINGLE engine is driving every monitor is the shared `tick` counter: it lives
// in one isolate and every view shows the identical value in lockstep. Each
// view also shows its own "VIEW n" label and a distinct background colour, so
// you can tell the outputs apart and confirm each is a separate view.
//
// This uses Flutter's multi-view API (runWidget + View/ViewCollection). It must
// be built against an engine that supports multi-view; verify at bundle-build
// time. Extra views appear via FlutterEngineAddView on the embedder side.
//
// With MULTI_VIEW_PV_PRODUCER set to a built pv_bench producer
// (test/integration/pv_bench/producer), the view whose id is MULTI_VIEW_PV_VIEW
// (default 1) also shows a platform view: a band the producer sweeps across a
// buffer of its own, which the shell composites into that view (#965).

import 'dart:async';
import 'dart:ffi' as ffi;
import 'dart:io';
import 'dart:ui' show ViewFocusEvent;

import 'package:flutter/foundation.dart';
import 'package:flutter/gestures.dart';
import 'package:flutter/rendering.dart';
import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';

const String _pvType = 'pv_bench';

// The view that shows the platform view, or null for none.
final int? _pvView = _registerProducer()
    ? int.tryParse(Platform.environment['MULTI_VIEW_PV_VIEW'] ?? '') ?? 1
    : null;

bool _registerProducer() {
  final String? path = Platform.environment['MULTI_VIEW_PV_PRODUCER'];
  if (path == null || path.isEmpty) {
    return false;
  }
  try {
    final ffi.DynamicLibrary lib = ffi.DynamicLibrary.open(path);
    lib.lookupFunction<ffi.Void Function(), void Function()>(
      'pv_bench_register',
    )();
    // ignore: avoid_print
    print('multi_view_test platform view producer from $path');
    return true;
  } on Object catch (e) {
    // ignore: avoid_print
    print('multi_view_test platform view producer FAILED: $e');
    return false;
  }
}

void main() {
  final int? pv = _pvView;
  if (pv != null) {
    // ignore: avoid_print
    print('multi_view_test platform view in view $pv');
  }
  runWidget(const MultiViewTestApp());
  if ((Platform.environment['MULTI_VIEW_INPUT_LOG'] ?? '').isNotEmpty) {
    _logInput();
  }
}

// Every pointer event and key event the app is sent, one line each, for the
// seats test (#897): which device, which view, and what happened.
void _logInput() {
  GestureBinding.instance.pointerRouter.addGlobalRoute((PointerEvent e) {
    if (e is PointerHoverEvent) {
      return;
    }
    // Named here: a release build minifies runtimeType.
    final String what = switch (e) {
      PointerAddedEvent() => 'added',
      PointerRemovedEvent() => 'removed',
      PointerDownEvent() => 'down',
      PointerMoveEvent() => 'move',
      PointerUpEvent() => 'up',
      PointerCancelEvent() => 'cancel',
      _ => 'other',
    };
    // ignore: avoid_print
    print(
      'multi_view_test input view ${e.viewId} ${e.kind.name} '
      'device ${e.device} $what '
      'at ${e.position.dx.round()},${e.position.dy.round()}',
    );
  });
  HardwareKeyboard.instance.addHandler((KeyEvent e) {
    final String what = switch (e) {
      KeyDownEvent() => 'down',
      KeyRepeatEvent() => 'repeat',
      KeyUpEvent() => 'up',
      _ => 'other',
    };
    // ignore: avoid_print
    print(
      'multi_view_test key $what '
      '0x${e.physicalKey.usbHidUsage.toRadixString(16)}',
    );
    return false;
  });
}

/// Renders one widget tree per live FlutterView and rebuilds when the set of
/// views changes (embedder AddView/RemoveView). Owns the shared tick that
/// proves a single engine drives all views.
class MultiViewTestApp extends StatefulWidget {
  const MultiViewTestApp({super.key});

  @override
  State<MultiViewTestApp> createState() => _MultiViewTestAppState();
}

class _MultiViewTestAppState extends State<MultiViewTestApp>
    with WidgetsBindingObserver {
  final ValueNotifier<int> _tick = ValueNotifier<int>(0);
  Timer? _timer;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    // One timer in one isolate. Every view reads this same notifier, so a
    // single engine shows the same value on every monitor in lockstep.
    _timer = Timer.periodic(const Duration(milliseconds: 100), (_) {
      _tick.value = _tick.value + 1;
    });
    _reportDisplays();
  }

  // Fires when a view is added, removed, or resized — rebuild the collection.
  @override
  void didChangeMetrics() {
    _reportDisplays();
    setState(() {});
  }

  // One line per focus change, which the harness checks with a keyboard
  // whose focus moves between the views' windows.
  @override
  void didChangeViewFocus(ViewFocusEvent event) {
    // ignore: avoid_print
    print('multi_view_test focus view ${event.viewId} ${event.state.name}');
  }

  // One line per view, which the harness checks: every view on a display of
  // its own, and every display one the engine was told about.
  void _reportDisplays() {
    for (final FlutterView v
        in WidgetsBinding.instance.platformDispatcher.views) {
      // ignore: avoid_print
      print('multi_view_test view ${v.viewId} ${_describeDisplay(v)}');
    }
  }

  @override
  void dispose() {
    _timer?.cancel();
    WidgetsBinding.instance.removeObserver(this);
    _tick.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    final List<FlutterView> views =
        WidgetsBinding.instance.platformDispatcher.views.toList();
    return ViewCollection(
      views: <Widget>[
        for (int i = 0; i < views.length; i++)
          View(
            view: views[i],
            child: _ViewContent(
              index: i,
              viewId: views[i].viewId,
              tick: _tick,
            ),
          ),
      ],
    );
  }
}

/// A self-contained per-view tree (no MaterialApp — that assumes one view).
// The view's display as the engine reports it. A view whose display id was
// never published throws here, which is the failure this test exists to catch.
String _describeDisplay(FlutterView v) {
  try {
    final d = v.display;
    return 'display ${d.id} ${d.size.width.round()}x${d.size.height.round()} '
        '@${d.refreshRate.toStringAsFixed(2)}Hz dpr ${v.devicePixelRatio}';
  } catch (e) {
    return 'display lookup THREW: $e';
  }
}

class _ViewContent extends StatelessWidget {
  const _ViewContent({
    required this.index,
    required this.viewId,
    required this.tick,
  });

  final int index;
  final int viewId;
  final ValueNotifier<int> tick;

  static const List<Color> _colors = <Color>[
    Color(0xFF1565C0), // blue
    Color(0xFFC62828), // red
    Color(0xFF2E7D32), // green
    Color(0xFF6A1B9A), // purple
  ];

  @override
  Widget build(BuildContext context) {
    return Directionality(
      textDirection: TextDirection.ltr,
      child: DefaultTextStyle(
        style: const TextStyle(color: Color(0xFFFFFFFF), fontSize: 32),
        child: ColoredBox(
          color: _colors[index % _colors.length],
          child: Center(
            child: ValueListenableBuilder<int>(
              valueListenable: tick,
              builder: (BuildContext context, int t, Widget? _) {
                return Column(
                  mainAxisSize: MainAxisSize.min,
                  children: <Widget>[
                    Text(
                      'VIEW $index',
                      style: const TextStyle(
                        fontSize: 120,
                        fontWeight: FontWeight.bold,
                      ),
                    ),
                    Text('viewId $viewId'),
                    Text(_describeDisplay(View.of(context))),
                    const SizedBox(height: 24),
                    // Shared across all views -> identical on every monitor when
                    // one engine drives them. A mismatch means separate engines.
                    Text(
                      'tick $t',
                      style: const TextStyle(fontSize: 72),
                    ),
                    if (_pvView == viewId) ...<Widget>[
                      const SizedBox(height: 24),
                      const SizedBox(
                        width: 320,
                        height: 180,
                        child: _ProducerView(),
                      ),
                    ],
                  ],
                );
              },
            ),
          ),
        ),
      ),
    );
  }
}

// A platform view of the pv_bench producer's type, created over the platform
// views channel as pv_bench itself does (no plugin package in this app).
class _ProducerView extends StatelessWidget {
  const _ProducerView();

  @override
  Widget build(BuildContext context) {
    final double dpr = MediaQuery.of(context).devicePixelRatio;
    final int flutterView = View.of(context).viewId;
    return LayoutBuilder(
      builder: (BuildContext context, BoxConstraints constraints) {
        return PlatformViewLink(
          viewType: _pvType,
          surfaceFactory: (BuildContext context, PlatformViewController c) {
            return PlatformViewSurface(
              controller: c,
              hitTestBehavior: PlatformViewHitTestBehavior.transparent,
              gestureRecognizers: const <Factory<
                  OneSequenceGestureRecognizer>>{},
            );
          },
          onCreatePlatformView: (PlatformViewCreationParams params) {
            final _ProducerController controller = _ProducerController(
              id: params.id,
              flutterView: flutterView,
              width: constraints.maxWidth * dpr,
              height: constraints.maxHeight * dpr,
            );
            unawaited(
              controller.create().then((_) {
                params.onPlatformViewCreated(params.id);
              }),
            );
            return controller;
          },
        );
      },
    );
  }
}

class _ProducerController extends PlatformViewController {
  _ProducerController({
    required this.id,
    required this.flutterView,
    required this.width,
    required this.height,
  });

  final int id;
  // The Flutter view this goes in, sent as "viewId" so the producer can set
  // up for that view's display before its first frame (#979).
  final int flutterView;
  final double width;
  final double height;

  bool _created = false;
  Future<void>? _creation;

  @override
  int get viewId => id;

  @override
  bool get awaitingCreation => !_created;

  @override
  Future<void> create({Size? size, Offset? position}) =>
      _creation ??= _createOnce();

  Future<void> _createOnce() async {
    await SystemChannels.platform_views.invokeMethod<void>(
      'create',
      <String, Object>{
        'id': id,
        'viewType': _pvType,
        'direction': 0,
        'width': width,
        'height': height,
        'viewId': flutterView,
      },
    );
    _created = true;
  }

  @override
  Future<void> dispatchPointerEvent(PointerEvent event) async {}

  @override
  Future<void> clearFocus() async {}

  @override
  Future<void> dispose() async {
    if (!_created) {
      return;
    }
    await SystemChannels.platform_views.invokeMethod<void>(
      'dispose',
      <String, Object>{'id': id},
    );
  }
}
