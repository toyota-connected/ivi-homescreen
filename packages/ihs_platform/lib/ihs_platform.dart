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

/// What the ivi-homescreen shell knows about the host: the OS and the shell,
/// memory, and network.
///
/// A value the host cannot give is null.  On anything other than
/// ivi-homescreen the channel is not there, and each call returns null.
library ihs_platform;

import 'dart:async';

import 'package:flutter/services.dart';

const MethodChannel _channel = MethodChannel('ihs/platform');

Future<Map<Object?, Object?>?> _call(String method, [Object? args]) async {
  try {
    return await _channel.invokeMapMethod<Object?, Object?>(method, args);
  } on MissingPluginException {
    return null;
  }
}

String? _string(Map<Object?, Object?> m, String key) => m[key] as String?;
int? _int(Map<Object?, Object?> m, String key) => m[key] as int?;
double? _double(Map<Object?, Object?> m, String key) =>
    (m[key] as num?)?.toDouble();
bool? _bool(Map<Object?, Object?> m, String key) => m[key] as bool?;
Map<Object?, Object?> _map(Map<Object?, Object?> m, String key) =>
    (m[key] as Map<Object?, Object?>?) ?? const <Object?, Object?>{};
List<Map<Object?, Object?>> _maps(Map<Object?, Object?> m, String key) =>
    ((m[key] as List<Object?>?) ?? const <Object?>[])
        .cast<Map<Object?, Object?>>();

/// The OS, from os-release and uname.
class OsInfo {
  OsInfo._(Map<Object?, Object?> m)
    : id = _string(m, 'id'),
      versionId = _string(m, 'versionId'),
      prettyName = _string(m, 'prettyName'),
      kernel = _string(m, 'kernel'),
      machine = _string(m, 'machine'),
      hostname = _string(m, 'hostname');

  /// os-release `ID`, e.g. `debian`.
  final String? id;

  /// os-release `VERSION_ID`, e.g. `12`.
  final String? versionId;

  /// os-release `PRETTY_NAME`.
  final String? prettyName;

  /// Kernel release, e.g. `6.6.51+rpt-rpi-2712`.
  final String? kernel;

  /// Machine, e.g. `aarch64`.
  final String? machine;
  final String? hostname;
}

/// The shell and the engine it runs.
class ShellInfo {
  ShellInfo._(Map<Object?, Object?> m)
    : name = _string(m, 'name'),
      version = _string(m, 'version'),
      buildNumber = _string(m, 'buildNumber'),
      gitCommit = _string(m, 'gitCommit'),
      backend = _string(m, 'backend'),
      runtimeMode = _string(m, 'runtimeMode'),
      impeller = _bool(m, 'impeller');

  final String? name;
  final String? version;
  final String? buildNumber;
  final String? gitCommit;

  /// The backend the shell drives, e.g. `drm-kms-egl` or `wayland-vulkan`.
  final String? backend;

  /// `aot`, `jit_release` or `debug`.
  final String? runtimeMode;

  /// Whether the engine renders with Impeller.
  final bool? impeller;
}

/// Values that do not change while the shell runs.
class SystemInfo {
  SystemInfo._(Map<Object?, Object?> m)
    : os = OsInfo._(_map(m, 'os')),
      shell = ShellInfo._(_map(m, 'shell'));

  final OsInfo os;
  final ShellInfo shell;
}

/// A memory snapshot, in bytes.
class MemoryInfo {
  MemoryInfo._(Map<Object?, Object?> m)
    : total = _int(m, 'total'),
      available = _int(m, 'available'),
      swapTotal = _int(m, 'swapTotal'),
      swapFree = _int(m, 'swapFree'),
      cmaTotal = _int(m, 'cmaTotal'),
      cmaFree = _int(m, 'cmaFree'),
      rss = _int(m, 'rss'),
      peakRss = _int(m, 'peakRss');

  final int? total;

  /// What can be allocated without swapping: the number to watch, not free
  /// memory.
  final int? available;
  final int? swapTotal;
  final int? swapFree;

  /// The contiguous memory pool dma-heap buffers come from; null when the
  /// kernel has none.
  final int? cmaTotal;
  final int? cmaFree;

  /// This process's resident size, and its peak.
  final int? rss;
  final int? peakRss;
}

/// One address of an interface.
class InterfaceAddress {
  InterfaceAddress._(Map<Object?, Object?> m)
    : family = _string(m, 'family') ?? '',
      address = _string(m, 'address') ?? '',
      prefix = _int(m, 'prefix') ?? 0;

  /// `ipv4` or `ipv6`.
  final String family;
  final String address;
  final int prefix;

  @override
  String toString() => '$address/$prefix';
}

/// One network interface.
class NetworkInterfaceInfo {
  NetworkInterfaceInfo._(Map<Object?, Object?> m)
    : name = _string(m, 'name') ?? '',
      type = _string(m, 'type') ?? 'other',
      mac = _string(m, 'mac'),
      up = _bool(m, 'up') ?? false,
      carrier = _bool(m, 'carrier'),
      speedMbps = _int(m, 'speedMbps'),
      mtu = _int(m, 'mtu'),
      addresses = _maps(m, 'addresses').map(InterfaceAddress._).toList();

  final String name;

  /// `ethernet`, `wireless`, `loopback`, `can` or `other`.
  final String type;
  final String? mac;

  /// Administratively up.
  final bool up;

  /// Link detected; null when the kernel cannot say (a down link).
  final bool? carrier;
  final int? speedMbps;
  final int? mtu;
  final List<InterfaceAddress> addresses;
}

/// A default route.
class DefaultRoute {
  DefaultRoute._(Map<Object?, Object?> m)
    : family = _string(m, 'family') ?? '',
      gateway = _string(m, 'gateway') ?? '',
      interface = _string(m, 'interface') ?? '';

  final String family;
  final String gateway;
  final String interface;
}

/// A network snapshot.
class NetworkInfo {
  NetworkInfo._(Map<Object?, Object?> m)
    : interfaces = _maps(m, 'interfaces').map(NetworkInterfaceInfo._).toList(),
      defaultRoutes = _maps(m, 'defaultRoutes').map(DefaultRoute._).toList(),
      dnsServers = ((m['dnsServers'] as List<Object?>?) ?? const <Object?>[])
          .cast<String>();

  final List<NetworkInterfaceInfo> interfaces;
  final List<DefaultRoute> defaultRoutes;

  /// From resolv.conf.  Under systemd-resolved this is its local stub, not
  /// the upstream server.
  final List<String> dnsServers;
}

/// A screen backlight's level, read when the report was sent.
class Backlight {
  Backlight._(Map<Object?, Object?> m)
    : level = _int(m, 'level') ?? 0,
      max = _int(m, 'max') ?? 0,
      writable = _bool(m, 'writable') ?? true;

  /// 0..[max].  0 may turn the panel dark.
  final int level;
  final int max;

  /// False once [IhsPlatform.setBacklight] has been refused, until a set
  /// succeeds; true before any set, since only trying tells.  An app can
  /// hide its brightness control when this is false.
  final bool writable;
}

/// The output a view is on, as the shell last told the engine.
class OutputInfo {
  OutputInfo._(Map<Object?, Object?> m)
    : viewId = _int(m, 'viewId') ?? 0,
      output = _string(m, 'output'),
      widthPx = _int(m, 'widthPx') ?? 0,
      heightPx = _int(m, 'heightPx') ?? 0,
      refreshHz = _double(m, 'refreshHz'),
      widthMm = _int(m, 'widthMm'),
      heightMm = _int(m, 'heightMm'),
      densityDpi = _double(m, 'densityDpi'),
      pixelRatio = _double(m, 'pixelRatio') ?? 1.0,
      outputScale = _double(m, 'outputScale') ?? 1.0,
      pixelRatioSource = _string(m, 'pixelRatioSource') ?? 'default',
      backlight = m['backlight'] == null
          ? null
          : Backlight._(_map(m, 'backlight'));

  /// The Flutter view id: 0 for the implicit view.
  final int viewId;

  /// Connector or wl_output name, e.g. `HDMI-A-1`; null when unknown.
  final String? output;

  /// The extent the view was given, in physical pixels.
  final int widthPx;
  final int heightPx;
  final double? refreshHz;

  /// Physical size, as the output reports it.  Only the DRM backends know it
  /// today.
  final int? widthMm;
  final int? heightMm;

  /// Pixels per inch, from the physical size when that is believable.
  final double? densityDpi;

  /// The ratio Flutter lays out with, `outputScale` included.
  final double pixelRatio;

  /// A Wayland output's buffer scale; 1 elsewhere.
  final double outputScale;

  /// `app` (set with [IhsPlatform.setPixelRatio]), `pixel_ratio` (the
  /// config), `reference_dpi` (the output's density) or `default`.
  final String pixelRatioSource;

  /// The output's backlight; null when it has none the shell can set.  Only
  /// the DRM backends report one, on the one view on a panel connector (eDP,
  /// LVDS, DSI or DPI).
  final Backlight? backlight;
}

/// The shell's ihs/platform channel.
class IhsPlatform {
  IhsPlatform._();

  static final StreamController<List<OutputInfo>> _outputs =
      StreamController<List<OutputInfo>>.broadcast(
        onListen: _listen,
        onCancel: _unlisten,
      );

  static void _listen() {
    _channel.setMethodCallHandler((call) async {
      if (call.method == 'outputChanged') {
        final m =
            (call.arguments as Map<Object?, Object?>?) ??
            const <Object?, Object?>{};
        _outputs.add(_maps(m, 'outputs').map(OutputInfo._).toList());
      }
    });
  }

  static void _unlisten() => _channel.setMethodCallHandler(null);

  /// Every view's output when any of them changes: a mode, a hotplug, a
  /// pixel ratio.
  static Stream<List<OutputInfo>> get onOutputChanged => _outputs.stream;

  /// The output view [viewId] is on.  Throws [PlatformException]
  /// `unknown_view` when this engine has no such view.
  static Future<OutputInfo?> getOutput([int viewId = 0]) async {
    final m = await _call('getOutput', <String, Object?>{'viewId': viewId});
    return m == null ? null : OutputInfo._(m);
  }

  /// The smallest and largest ratio [setPixelRatio] takes.
  static const double minPixelRatio = 0.25;
  static const double maxPixelRatio = 8.0;

  /// Lay view [viewId] out at [ratio] logical pixels per physical pixel,
  /// before a Wayland output's scale.  Overrides the config's `pixel_ratio`
  /// and `reference_dpi` for that view alone, and lasts through mode changes
  /// and hotplugs until [resetPixelRatio].  Returns the view's output at the
  /// new ratio.  Throws [PlatformException] `bad_args` for a ratio outside
  /// [minPixelRatio]..[maxPixelRatio], `unknown_view` when this engine has no
  /// such view.
  static Future<OutputInfo?> setPixelRatio(
    double ratio, {
    int viewId = 0,
  }) async {
    final m = await _call('setPixelRatio', <String, Object?>{
      'viewId': viewId,
      'ratio': ratio,
    });
    return m == null ? null : OutputInfo._(m);
  }

  /// Hand view [viewId]'s ratio back to the config.
  static Future<OutputInfo?> resetPixelRatio({int viewId = 0}) async {
    final m = await _call('resetPixelRatio', <String, Object?>{
      'viewId': viewId,
    });
    return m == null ? null : OutputInfo._(m);
  }

  /// The largest extent [resize] takes, in physical pixels.
  static const int maxExtent = 16384;

  /// Size view [viewId] to [width] x [height] physical pixels.  drm-kms-egl
  /// frames view 0 at that size on the current mode, clamped to it; a Wayland
  /// window resizes itself unless it is fullscreen or maximized.  The resize
  /// is not done when this returns: [onOutputChanged] reports the size the
  /// view got.  Throws [PlatformException] `bad_args` for a size outside
  /// 1..[maxExtent], `unknown_view` when this engine has no such view, and
  /// `not_supported` when the backend or the window cannot be resized.
  static Future<void> resize(int width, int height, {int viewId = 0}) async {
    try {
      await _channel.invokeMethod<void>('resize', <String, Object?>{
        'viewId': viewId,
        'width': width,
        'height': height,
      });
    } on MissingPluginException {
      return;
    }
  }

  /// Size view [viewId] as the config does again.
  static Future<void> resetSize({int viewId = 0}) async {
    try {
      await _channel.invokeMethod<void>('resetSize', <String, Object?>{
        'viewId': viewId,
      });
    } on MissingPluginException {
      return;
    }
  }

  /// Set view [viewId]'s backlight to [level], 0..[Backlight.max].  The level
  /// stays when the shell exits.  Returns the view's output at the new level.
  /// Throws [PlatformException] `bad_args` for a level out of range,
  /// `unknown_view` when this engine has no such view, `not_supported` when
  /// the view has no backlight, and `refused` when neither logind nor the
  /// sysfs file would take it.
  static Future<OutputInfo?> setBacklight(int level, {int viewId = 0}) async {
    final m = await _call('setBacklight', <String, Object?>{
      'viewId': viewId,
      'level': level,
    });
    return m == null ? null : OutputInfo._(m);
  }

  /// Every view's output, view 0 first.
  static Future<List<OutputInfo>?> getOutputs() async {
    try {
      final l = await _channel.invokeListMethod<Object?>('getOutputs');
      return l?.cast<Map<Object?, Object?>>().map(OutputInfo._).toList();
    } on MissingPluginException {
      return null;
    }
  }

  static Future<SystemInfo?> getSystemInfo() async {
    final m = await _call('getSystemInfo');
    return m == null ? null : SystemInfo._(m);
  }

  static Future<MemoryInfo?> getMemoryInfo() async {
    final m = await _call('getMemoryInfo');
    return m == null ? null : MemoryInfo._(m);
  }

  static Future<NetworkInfo?> getNetworkInfo() async {
    final m = await _call('getNetworkInfo');
    return m == null ? null : NetworkInfo._(m);
  }
}
