// Copyright 2026 Toyota Connected North America
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Calls each ihs/platform method once at start-up, prints what came back and
// a PASS or FAIL line per check, and shows the same on screen.

import 'package:flutter/services.dart';
import 'package:flutter/widgets.dart';
import 'package:ihs_platform/ihs_platform.dart';

final List<String> _lines = <String>[];

void _log(String s) {
  _lines.add(s);
  debugPrint('platform_info_test: $s');
}

void _check(String name, bool ok, [String detail = '']) =>
    _log('${ok ? 'PASS' : 'FAIL'} $name${detail.isEmpty ? '' : ': $detail'}');

String _mb(int? bytes) =>
    bytes == null ? '-' : '${(bytes / (1024 * 1024)).toStringAsFixed(0)} MB';

Future<void> _run() async {
  final system = await IhsPlatform.getSystemInfo();
  _check('getSystemInfo', system != null);
  if (system != null) {
    final os = system.os;
    final sh = system.shell;
    _log(
      'os ${os.prettyName} (${os.id} ${os.versionId}) kernel ${os.kernel} '
      '${os.machine} host ${os.hostname}',
    );
    _log(
      'shell ${sh.name} ${sh.version} build ${sh.buildNumber} '
      '${sh.gitCommit} backend ${sh.backend} runtime ${sh.runtimeMode} '
      'impeller ${sh.impeller}',
    );
    _check('os kernel', (os.kernel ?? '').isNotEmpty);
    _check('shell backend', (sh.backend ?? '').isNotEmpty);
    _check(
      'runtime mode',
      const ['aot', 'jit_release', 'debug'].contains(sh.runtimeMode),
    );
  }

  final memory = await IhsPlatform.getMemoryInfo();
  _check('getMemoryInfo', memory != null);
  if (memory != null) {
    _log(
      'memory total ${_mb(memory.total)} available ${_mb(memory.available)}'
      ' swap ${_mb(memory.swapFree)}/${_mb(memory.swapTotal)}'
      ' cma ${_mb(memory.cmaFree)}/${_mb(memory.cmaTotal)}'
      ' rss ${_mb(memory.rss)} peak ${_mb(memory.peakRss)}',
    );
    _check('memory total', (memory.total ?? 0) > 0);
    _check(
      'available <= total',
      (memory.available ?? 0) <= (memory.total ?? 0),
    );
    _check('rss', (memory.rss ?? 0) > 0);
  }

  final network = await IhsPlatform.getNetworkInfo();
  _check('getNetworkInfo', network != null);
  if (network != null) {
    for (final i in network.interfaces) {
      _log(
        'if ${i.name} ${i.type} up=${i.up} carrier=${i.carrier} '
        'speed=${i.speedMbps} mtu=${i.mtu} mac=${i.mac} ${i.addresses}',
      );
    }
    for (final r in network.defaultRoutes) {
      _log('default ${r.family} via ${r.gateway} dev ${r.interface}');
    }
    _log('dns ${network.dnsServers}');
    _check('interfaces', network.interfaces.isNotEmpty);
  }
  final out = await IhsPlatform.getOutput();
  _check('getOutput', out != null);
  if (out != null) {
    _log(
      'output view ${out.viewId} ${out.output} ${out.widthPx}x${out.heightPx}'
      ' @${out.refreshHz?.toStringAsFixed(2)} Hz'
      ' ${out.widthMm}x${out.heightMm} mm'
      ' ${out.densityDpi?.toStringAsFixed(1)} dpi'
      ' ratio ${out.pixelRatio} (${out.pixelRatioSource}, scale'
      ' ${out.outputScale})',
    );
    _check('output extent', out.widthPx > 0 && out.heightPx > 0);
    _check('output pixel ratio', out.pixelRatio > 0);
  }
  final all = await IhsPlatform.getOutputs();
  for (final o in all ?? const <OutputInfo>[]) {
    _log('view ${o.viewId} on ${o.output} ${o.widthPx}x${o.heightPx} '
        '${o.widthMm}x${o.heightMm} mm ${o.densityDpi?.toStringAsFixed(1)} dpi '
        'ratio ${o.pixelRatio.toStringAsFixed(2)} (${o.pixelRatioSource})');
  }
  _check(
    'getOutputs',
    (all ?? const []).isNotEmpty && all!.first.viewId == 0,
    '${all?.length} view(s)',
  );
  try {
    await IhsPlatform.getOutput(9999);
    _check('unknown view', false, 'no error');
  } on PlatformException catch (e) {
    _check('unknown view', e.code == 'unknown_view', e.code);
  }
  for (final o in all ?? const <OutputInfo>[]) {
    await _checkSetPixelRatio(o);
  }
  try {
    await IhsPlatform.setPixelRatio(100);
    _check('ratio out of range', false, 'no error');
  } on PlatformException catch (e) {
    _check('ratio out of range', e.code == 'bad_args', e.code);
  }
  try {
    await IhsPlatform.setPixelRatio(1.5, viewId: 9999);
    _check('set unknown view', false, 'no error');
  } on PlatformException catch (e) {
    _check('set unknown view', e.code == 'unknown_view', e.code);
  }
  for (final o in all ?? const <OutputInfo>[]) {
    await _checkResize(o);
  }
  try {
    await IhsPlatform.resize(0, 100);
    _check('size out of range', false, 'no error');
  } on PlatformException catch (e) {
    _check('size out of range', e.code == 'bad_args', e.code);
  }
  for (final o in all ?? const <OutputInfo>[]) {
    await _checkBacklight(o);
  }
  _log('done');
}

// A view with a backlight: set it to half, check, then put it back.  A view
// without one must say not_supported.
Future<void> _checkBacklight(OutputInfo o) async {
  final id = o.viewId;
  final b = o.backlight;
  if (b == null) {
    _log('view $id has no backlight');
    try {
      await IhsPlatform.setBacklight(1, viewId: id);
      _check('setBacklight view $id', false, 'no error');
    } on PlatformException catch (e) {
      _check('setBacklight view $id', e.code == 'not_supported', e.code);
    }
    return;
  }
  _log('view $id backlight ${b.level}/${b.max}');
  final half = b.max ~/ 2 == 0 ? 1 : b.max ~/ 2;
  final OutputInfo? set;
  try {
    set = await IhsPlatform.setBacklight(half, viewId: id);
  } on PlatformException catch (e) {
    _check('setBacklight view $id', false, '${e.code}: ${e.message}');
    final after = await IhsPlatform.getOutput(id);
    _check('backlight view $id not writable after refusal',
        after?.backlight?.writable == false,
        '${after?.backlight?.writable}');
    return;
  }
  _check('setBacklight view $id', set?.backlight?.level == half,
      '${set?.backlight?.level} want $half');
  final read = await IhsPlatform.getOutput(id);
  _check('backlight view $id read back', read?.backlight?.level == half,
      '${read?.backlight?.level}');
  _check('backlight view $id writable', read?.backlight?.writable == true,
      '${read?.backlight?.writable}');
  try {
    await IhsPlatform.setBacklight(b.max + 1, viewId: id);
    _check('backlight out of range', false, 'no error');
  } on PlatformException catch (e) {
    _check('backlight out of range', e.code == 'bad_args', e.code);
  }
  final back = await IhsPlatform.setBacklight(b.level, viewId: id);
  _check('backlight view $id put back', back?.backlight?.level == b.level,
      '${back?.backlight?.level} want ${b.level}');
}

// Flutter's own size for view [id], once a frame has gone by.
Future<Size?> _flutterSize(int id) async {
  await Future<void>.delayed(const Duration(milliseconds: 300));
  for (final v in WidgetsBinding.instance.platformDispatcher.views) {
    if (v.viewId == id) {
      return v.physicalSize;
    }
  }
  return null;
}

// The next outputChanged that reports view [id] at [w] x [h], or null after
// two seconds.
Future<OutputInfo?> _sizeReported(int id, int w, int h) => IhsPlatform
    .onOutputChanged
    .map((l) => l.where((o) => o.viewId == id).firstOrNull)
    .where((o) => o != null && o.widthPx == w && o.heightPx == h)
    .first
    .timeout(const Duration(seconds: 2), onTimeout: () => null);

// Size view [o] to three quarters of its extent, see the report and Flutter
// follow, then hand it back.  A backend that cannot says not_supported.
Future<void> _checkResize(OutputInfo o) async {
  final id = o.viewId;
  // Even, so a Wayland output scale of 2 maps it to whole logical px.
  final w = (o.widthPx * 3 ~/ 4) & ~1;
  final h = (o.heightPx * 3 ~/ 4) & ~1;
  final reported = _sizeReported(id, w, h);
  try {
    await IhsPlatform.resize(w, h, viewId: id);
  } on PlatformException catch (e) {
    _check('resize view $id', e.code == 'not_supported', e.code);
    return;
  }
  final got = await reported;
  _check('resize view $id reported', got != null,
      got == null ? 'no outputChanged at ${w}x$h' : '${w}x$h');
  final seen = await _flutterSize(id);
  _check('view $id laid out at it',
      seen != null && seen.width == w && seen.height == h,
      '${seen?.width}x${seen?.height}');
  final back = _sizeReported(id, o.widthPx, o.heightPx);
  await IhsPlatform.resetSize(viewId: id);
  _check('resetSize view $id reported', await back != null,
      '${o.widthPx}x${o.heightPx}');
  final again = await _flutterSize(id);
  _check(
      'view $id back at its size',
      again != null &&
          again.width == o.widthPx &&
          again.height == o.heightPx,
      '${again?.width}x${again?.height}');
}

bool _near(double a, double b) => (a - b).abs() < 0.01;

// The ratio Flutter itself has for view [id], once a frame has gone by.
Future<double?> _flutterRatio(int id) async {
  await Future<void>.delayed(const Duration(milliseconds: 300));
  for (final v in WidgetsBinding.instance.platformDispatcher.views) {
    if (v.viewId == id) {
      return v.devicePixelRatio;
    }
  }
  return null;
}

// Set view [o]'s ratio to half again its base, see it reach the reply and
// Flutter, then hand it back.
Future<void> _checkSetPixelRatio(OutputInfo o) async {
  final id = o.viewId;
  final base = o.pixelRatio / o.outputScale;
  final want = (base * 1.5).clamp(
    IhsPlatform.minPixelRatio,
    IhsPlatform.maxPixelRatio,
  );
  final set = await IhsPlatform.setPixelRatio(want, viewId: id);
  _check(
    'setPixelRatio view $id',
    set != null &&
        set.pixelRatioSource == 'app' &&
        _near(set.pixelRatio, want * o.outputScale),
    '${set?.pixelRatio} (${set?.pixelRatioSource}), wanted '
        '${want * o.outputScale}',
  );
  final seen = await _flutterRatio(id);
  _check(
    'view $id lays out at it',
    seen != null && _near(seen, want * o.outputScale),
    '$seen',
  );
  final reset = await IhsPlatform.resetPixelRatio(viewId: id);
  _check(
    'resetPixelRatio view $id',
    reset != null &&
        reset.pixelRatioSource == o.pixelRatioSource &&
        _near(reset.pixelRatio, o.pixelRatio),
    '${reset?.pixelRatio} (${reset?.pixelRatioSource})',
  );
  final back = await _flutterRatio(id);
  _check(
    'view $id back at its ratio',
    back != null && _near(back, o.pixelRatio),
    '$back',
  );
}

void main() {
  WidgetsFlutterBinding.ensureInitialized();
  IhsPlatform.onOutputChanged.listen((outputs) {
    for (final o in outputs) {
      _log(
        'outputChanged view ${o.viewId} ${o.output} '
        '${o.widthPx}x${o.heightPx} ratio ${o.pixelRatio}',
      );
    }
    _notifier.value++;
  });
  runApp(const _App());
  _run().then((_) => _notifier.value++);
}

final ValueNotifier<int> _notifier = ValueNotifier<int>(0);

class _App extends StatelessWidget {
  const _App();

  @override
  Widget build(BuildContext context) => Directionality(
        textDirection: TextDirection.ltr,
        child: ColoredBox(
          color: const Color(0xFF101418),
          child: ValueListenableBuilder<int>(
            valueListenable: _notifier,
            builder: (_, __, ___) => ListView(
              padding: const EdgeInsets.all(16),
              children: [
                for (final l in _lines)
                  Text(
                    l,
                    style: TextStyle(
                      color: l.startsWith('FAIL')
                          ? const Color(0xFFFF6060)
                          : const Color(0xFFE0E0E0),
                      fontSize: 14,
                    ),
                  ),
              ],
            ),
          ),
        ),
      );
}
