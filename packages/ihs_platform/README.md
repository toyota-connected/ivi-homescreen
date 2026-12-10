# ihs_platform

What the ivi-homescreen shell knows about the host a Flutter app runs on, over
the shell's `ihs/platform` method channel (#991).

```dart
import 'package:ihs_platform/ihs_platform.dart';

final system = await IhsPlatform.getSystemInfo();
print('${system?.os.prettyName} on ${system?.shell.backend}');

final memory = await IhsPlatform.getMemoryInfo();
print('available ${memory?.available} of ${memory?.total} bytes');

final network = await IhsPlatform.getNetworkInfo();
for (final i in network?.interfaces ?? const []) {
  print('${i.name} ${i.type} up=${i.up} ${i.addresses}');
}
```

| Call | Returns |
|------|---------|
| `getSystemInfo()` | OS (`/etc/os-release`, kernel, machine, hostname) and shell (version, build, commit, backend, runtime mode, Impeller).  Fixed while the shell runs. |
| `getMemoryInfo()` | `/proc/meminfo` (total, available, swap, CMA) and this process's resident size and peak, in bytes. |
| `getNetworkInfo()` | Interfaces (type, MAC, up, carrier, speed, MTU, addresses), default routes, DNS servers. |

A value the host cannot give is null.  On a shell without the channel each
call returns null.

Not covered: Wi-Fi details (SSID, signal), which need nl80211 or
NetworkManager, and changing any configuration.
