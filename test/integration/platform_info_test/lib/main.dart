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
    _log('os ${os.prettyName} (${os.id} ${os.versionId}) kernel ${os.kernel} '
        '${os.machine} host ${os.hostname}');
    _log('shell ${sh.name} ${sh.version} build ${sh.buildNumber} '
        '${sh.gitCommit} backend ${sh.backend} runtime ${sh.runtimeMode} '
        'impeller ${sh.impeller}');
    _check('os kernel', (os.kernel ?? '').isNotEmpty);
    _check('shell backend', (sh.backend ?? '').isNotEmpty);
    _check('runtime mode',
        const ['aot', 'jit_release', 'debug'].contains(sh.runtimeMode));
  }

  final memory = await IhsPlatform.getMemoryInfo();
  _check('getMemoryInfo', memory != null);
  if (memory != null) {
    _log('memory total ${_mb(memory.total)} available ${_mb(memory.available)}'
        ' swap ${_mb(memory.swapFree)}/${_mb(memory.swapTotal)}'
        ' cma ${_mb(memory.cmaFree)}/${_mb(memory.cmaTotal)}'
        ' rss ${_mb(memory.rss)} peak ${_mb(memory.peakRss)}');
    _check('memory total', (memory.total ?? 0) > 0);
    _check(
        'available <= total', (memory.available ?? 0) <= (memory.total ?? 0));
    _check('rss', (memory.rss ?? 0) > 0);
  }

  final network = await IhsPlatform.getNetworkInfo();
  _check('getNetworkInfo', network != null);
  if (network != null) {
    for (final i in network.interfaces) {
      _log('if ${i.name} ${i.type} up=${i.up} carrier=${i.carrier} '
          'speed=${i.speedMbps} mtu=${i.mtu} mac=${i.mac} ${i.addresses}');
    }
    for (final r in network.defaultRoutes) {
      _log('default ${r.family} via ${r.gateway} dev ${r.interface}');
    }
    _log('dns ${network.dnsServers}');
    _check('interfaces', network.interfaces.isNotEmpty);
  }
  _log('done');
}

void main() {
  WidgetsFlutterBinding.ensureInitialized();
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
                  Text(l,
                      style: TextStyle(
                          color: l.startsWith('FAIL')
                              ? const Color(0xFFFF6060)
                              : const Color(0xFFE0E0E0),
                          fontSize: 14)),
              ],
            ),
          ),
        ),
      );
}
