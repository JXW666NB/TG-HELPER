import 'dart:async';
import 'dart:io';
import 'dart:convert';

import 'package:http/http.dart' as http;

import 'package:flutter/material.dart';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';

import '../services/glasses_link.dart';
import 'glasses_tools_screens.dart';
import '../app_config.dart';
import '../services/pc_bridge.dart';
import '../services/lan_discovery.dart';

/// 穿戴设备页：参考小米运动健康的设备页组织方式，但面向智能眼镜。
///
/// 分工要点：眼镜连上 WiFi 之后本身就是独立设备，可以直接找电脑上的 AI 干活；
/// 手机只做两件事 —— ①通过 BLE 管理眼镜（配网、装应用、查找、下发电脑地址与密钥），
/// ②把自己管理的眼镜状态中继给电脑（眼镜上输验证码不方便）。
class WearableScreen extends StatefulWidget {
  const WearableScreen({super.key});

  @override
  State<WearableScreen> createState() => _WearableScreenState();
}

class _WearableScreenState extends State<WearableScreen> {
  final _link = GlassesLink.instance;
  StreamSubscription<Map<String, dynamic>>? _msgSub;

  bool _scanning = false;
  bool _autoConnecting = false;
  String _wifiHost = '';
  String _wifiState = '';
  String _wifiGestureLast = '';
  Timer? _discoverTimer;
  List<ScanResult> _results = [];
  StreamSubscription<List<ScanResult>>? _scanSub;

  String _page = '';
  String _app = '';
  String _firmware = '';
  int? _rssi;
  bool _finding = false;
  String _status = '';

  @override
  void initState() {
    super.initState();
    // Announce this phone so the computer lists it as online without being configured with an address.
    LanDiscovery.instance.startAnnouncing();
    WidgetsBinding.instance.addPostFrameCallback((_) => _autoDiscover());
    // Keep looking until the glasses answer. Entering this page is the wearer saying "connect to them", so stopping
    // after one broadcast left the page idle whenever the first probe was missed.
    _discoverTimer = Timer.periodic(const Duration(seconds: 5), (_) {
      if (!mounted) return;
      if (_wifiConnected) {
        _discoverTimer?.cancel();
        _discoverTimer = null;
        return;
      }
      _autoDiscover();
    });
    _msgSub = _link.messages.listen((m) {
      final t = m['t'];
      if (t == 'state') {
        setState(() {
          _page = (m['page'] ?? '').toString();
          _app = (m['app'] ?? '').toString();
          _firmware = (m['firmware'] ?? '').toString();
        });
      }
    });
  }

  @override
  void dispose() {
    _msgSub?.cancel();
    _scanSub?.cancel();
    super.dispose();
  }

  /// The glasses answer HTTP on the LAN and every control offered here over BLE also exists there, so the controller
  /// stays usable when the BLE link is refused.
  Future<void> _wifiDialog() async {
    final ctl = TextEditingController(text: _wifiHost.isEmpty ? '192.168.137.186' : _wifiHost);
    final host = await showDialog<String>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: const Text('网络控制眼镜'),
        content: TextField(controller: ctl, decoration: const InputDecoration(labelText: '眼镜 IP')),
        actions: [
          TextButton(onPressed: () => Navigator.pop(ctx), child: const Text('取消')),
          FilledButton(onPressed: () => Navigator.pop(ctx, ctl.text.trim()), child: const Text('连接')),
        ],
      ),
    );
    if (host == null || host.isEmpty) return;
    setState(() => _wifiHost = host);
    await _wifiCall('/ctl');
  }

  Future<Map<String, dynamic>?> _wifiCall(String path) async {
    // The glasses refuse control requests once a token exists, so every call that acts on them carries it.
    if (GlassesHttp.token.isNotEmpty && path.startsWith('/ctl') && !path.contains('tk=')) {
      path = path.contains('?') ? '$path&tk=${GlassesHttp.token}' : '$path?tk=${GlassesHttp.token}';
    }
    if (_wifiHost.isEmpty) return null;
    try {
      final r = await http
          .get(Uri.parse('http://$_wifiHost$path'))
          .timeout(const Duration(seconds: 8));
      final j = jsonDecode(utf8.decode(r.bodyBytes)) as Map<String, dynamic>;
      if (mounted) {
        final st = j['state'] is Map ? (j['state'] as Map) : const {};
        setState(() {
          _wifiState = 'Wi-Fi 已连接 $_wifiHost';
          _wifiConnected = true;
          _status = 'Wi-Fi 已连接：页面 ${st['page'] ?? '?'}，BLE ${st['ble'] ?? '?'}';
        });
      }
      return j;
    } catch (e) {
      if (mounted) {
        setState(() {
          _wifiState = '连接失败：$e';
          _status = 'Wi-Fi 连接失败：$e';
        });
      }
      return null;
    }
  }

  Future<void> _wifiGesture(int g) async {
    await _wifiCall('/ctl?gesture=$g');
    if (mounted) setState(() => _status = '已发送手势 $g');
  }

  Future<void> _wifiFind() async {
    await _wifiCall('/ctl?find=1');
    if (mounted) setState(() => _status = '已让眼镜响铃');
  }

  /// Find the glasses without asking the wearer for an address. The computer already tracks every client it serves,
  /// and the glasses are one of them, so the phone asks it and connects to the address it reports.
  Future<void> _autoDiscover() async {
    if (_wifiHost.isNotEmpty && _wifiConnected) return;

    // Broadcast discovery first: it needs no directory, no configured address and no computer. The glasses answer a
    // probe on udp/9999 and the reply's source address is what the phone should talk to.
    var found = await _discoverByBroadcast();
    if (found == null) {
      // The phone may be the hotspot host: then the glasses sit on the phone's own subnet and some Android builds do
      // not deliver the broadcast reply. Sweeping the /24 is slower but always finds them.
      found = await _sweepSubnet();
    }
    final host = found;
    if (host != null) {
      setState(() {
        _wifiHost = host;
        _status = '已发现眼镜：$host';
      });
      await _wifiCall('/ctl');
      if (_wifiConnected) return;
    }

    final base = AppConfig.instance.pcBridgeUrl;
    if (base.isEmpty) {
      setState(() => _status = '还没有配对电脑：可先用蓝牙，或在设置里填电脑地址');
      return;
    }
    setState(() => _status = '正在通过电脑查找眼镜…');
    try {
      final r = await http
          .get(Uri.parse('${base.replaceAll(RegExp(r"/+$"), "")}/api/clients'))
          .timeout(const Duration(seconds: 8));
      final j = jsonDecode(utf8.decode(r.bodyBytes)) as Map<String, dynamic>;
      final data = (j['data'] ?? j) as Map<String, dynamic>;
      final list = (data['clients'] as List?) ?? const [];
      Map<String, dynamic>? glasses;
      for (final c in list) {
        if (c is Map && (c['kind'] ?? '') == 'glasses') {
          glasses = Map<String, dynamic>.from(c);
          break;
        }
      }
      final ip = (glasses?['ip'] ?? '').toString();
      if (ip.isEmpty) {
        setState(() => _status = '电脑上没有眼镜的记录（眼镜需先连上这台电脑）');
        return;
      }
      setState(() {
        _wifiHost = ip;
        _status = '已发现眼镜 ${glasses?['id'] ?? ''} （$ip）';
      });
      await _wifiCall('/ctl');
    } catch (e) {
      setState(() => _status = '查找失败：$e');
    }
  }

  /// Send a probe to the broadcast address and wait for the glasses' answer.
  /// Scan every host on the local /24.
  ///
  /// Used when broadcast discovery finds nothing - typically when the phone is the hotspot host and the reply never
  /// reaches the app. Hosts are probed 32 at a time with a short timeout so the whole subnet takes a couple of seconds.
  Future<String?> _sweepSubnet() async {
    try {
      final ifaces = await NetworkInterface.list(type: InternetAddressType.IPv4, includeLoopback: false);
      for (final iface in ifaces) {
        for (final a in iface.addresses) {
          final parts = a.address.split('.');
          if (parts.length != 4) continue;
          final prefix = '${parts[0]}.${parts[1]}.${parts[2]}';
          for (var base = 1; base < 255; base += 32) {
            final probes = <Future<String?>>[];
            for (var i = base; i < base + 32 && i < 255; i++) {
              final host = '$prefix.$i';
              probes.add(() async {
                try {
                  final r = await http
                      .get(Uri.parse('http://$host/ctl'))
                      .timeout(const Duration(milliseconds: 500));
                  if (r.statusCode == 200 && r.body.contains('page')) return host;
                } catch (_) {}
                return null;
              }());
            }
            for (final hit in await Future.wait(probes)) {
              if (hit != null) return hit;
            }
          }
        }
      }
    } catch (_) {}
    return null;
  }

  Future<String?> _discoverByBroadcast() async {
    RawDatagramSocket? sock;
    try {
      sock = await RawDatagramSocket.bind(InternetAddress.anyIPv4, 0);
      sock.broadcastEnabled = true;
      final completer = Completer<String?>();
      sock.listen((event) {
        if (event != RawSocketEvent.read) return;
        final dg = sock!.receive();
        if (dg == null) return;
        final text = utf8.decode(dg.data, allowMalformed: true);
        if (text.contains('"tgos"') && !completer.isCompleted) {
          completer.complete(dg.address.address);
        }
      });
      for (var i = 0; i < 3; i++) {
        sock.send(utf8.encode('TGOS-DISCOVER'), InternetAddress('255.255.255.255'), 9999);
        final got = await completer.future.timeout(const Duration(milliseconds: 1500),
            onTimeout: () => null);
        if (got != null) return got;
      }
      return null;
    } catch (_) {
      return null;
    } finally {
      sock?.close();
    }
  }

  bool _wifiConnected = false;

  /// A panel that stays open: remote gestures are something the wearer does repeatedly, and closing the sheet after
  /// every press made continuous control impossible.
  Future<void> _openSetupWizard() async {
    await Navigator.of(context).push(MaterialPageRoute<void>(
      builder: (_) => GlassesSetupWizard(onFinished: (host) async {
        setState(() {
          _wifiHost = host;
          _status = '配网与配对完成：$host';
        });
        await _wifiCall('/ctl');
      }),
    ));
  }

  Future<void> _ensureHost() async {
    if (_wifiHost.isEmpty) await _autoDiscover();
  }

  Future<void> _openProvisionScreen() async {
    await _ensureHost();
    if (_wifiHost.isEmpty) {
      setState(() => _status = '还没有找到眼镜，无法进入配网');
      return;
    }
    if (!mounted) return;
    await Navigator.of(context).push(MaterialPageRoute<void>(
      builder: (_) => GlassesProvisionScreen(host: _wifiHost),
    ));
  }

  Future<void> _openPairScreen() async {
    await _ensureHost();
    if (_wifiHost.isEmpty) {
      setState(() => _status = '还没有找到眼镜，无法配对');
      return;
    }
    if (!mounted) return;
    await Navigator.of(context).push(MaterialPageRoute<void>(
      builder: (_) => GlassesPairScreen(host: _wifiHost),
    ));
  }

  Future<void> _openAiScreen() async {
    await _ensureHost();
    if (_wifiHost.isEmpty) {
      setState(() => _status = '还没有找到眼镜，无法设置 AI');
      return;
    }
    if (!mounted) return;
    await Navigator.of(context).push(MaterialPageRoute<void>(
      builder: (_) => GlassesAiScreen(host: _wifiHost),
    ));
  }

  Future<void> _openAppsScreen() async {
    await _ensureHost();
    if (_wifiHost.isEmpty) {
      setState(() => _status = '还没有找到眼镜，无法进入应用管理');
      return;
    }
    if (!mounted) return;
    await Navigator.of(context).push(MaterialPageRoute<void>(
      builder: (_) => GlassesAppsScreen(host: _wifiHost),
    ));
  }

  Future<void> _wifiGestureDialog() async {
    if (_wifiHost.isEmpty) {
      await _autoDiscover();
      if (_wifiHost.isEmpty) return;
    }
    if (!mounted) return;
    await showModalBottomSheet<void>(
      context: context,
      isScrollControlled: true,
      builder: (ctx) => StatefulBuilder(
        builder: (ctx, setSheet) => Padding(
          padding: const EdgeInsets.fromLTRB(16, 16, 16, 24),
          child: Column(
            mainAxisSize: MainAxisSize.min,
            crossAxisAlignment: CrossAxisAlignment.stretch,
            children: [
              Row(
                mainAxisAlignment: MainAxisAlignment.spaceBetween,
                children: [
                  const Text('远程手势', style: TextStyle(fontSize: 18, fontWeight: FontWeight.w600)),
                  TextButton(onPressed: () => Navigator.pop(ctx), child: const Text('关闭')),
                ],
              ),
              const SizedBox(height: 4),
              Text(_wifiGestureLast.isEmpty ? '每按一次发一个手势，面板不会关闭' : '已发送：$_wifiGestureLast',
                  style: TextStyle(color: Colors.grey[600], fontSize: 12)),
              const SizedBox(height: 12),
              for (final e in const {
                'right': '右滑（同意 / 返回）',
                'left': '左滑（拒绝）',
                'down': '下滑',
                'up': '上滑',
              }.entries)
                Padding(
                  padding: const EdgeInsets.symmetric(vertical: 4),
                  child: FilledButton(
                    onPressed: () async {
                      // The glasses match gesture names, not digits; sending the word keeps this working on any
                      // firmware version instead of depending on a numeric mapping.
                      await _wifiCall('/ctl?gesture=${e.key}');
                      setSheet(() => _wifiGestureLast = e.value);
                      if (mounted) setState(() => _status = '已发送手势 ${e.value}');
                    },
                    child: Text(e.value),
                  ),
                ),
            ],
          ),
        ),
      ),
    );
  }

  Future<void> _wifiApps() async {
    final j = await _wifiCall('/ctl?apps=1');
    if (j == null) return;
    final raw = (j['apps'] ?? '').toString();
    final apps = raw.split(',').where((e) => e.trim().isNotEmpty).toList();
    if (apps.isEmpty) {
      if (mounted) setState(() => _status = '眼镜没有报告应用列表');
      return;
    }
    if (!mounted) return;
    final pick = await showDialog<String>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: const Text('眼镜上的应用'),
        content: SizedBox(
          width: 320,
          child: ListView(
            shrinkWrap: true,
            children: [
              for (final a in apps)
                ListTile(title: Text(a), onTap: () => Navigator.pop(ctx, a)),
            ],
          ),
        ),
        actions: [TextButton(onPressed: () => Navigator.pop(ctx), child: const Text('关闭'))],
      ),
    );
    if (pick == null) return;
    await _wifiCall('/ctl?app=$pick');
    if (mounted) setState(() => _status = '已在眼镜上打开 $pick');
  }

  Future<void> _wifiSystemPage() async {
    final pick = await showDialog<String>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: const Text('眼镜页面'),
        content: Wrap(spacing: 12, runSpacing: 12, children: [
          for (final e in const {'notify': '通知中心', 'menu': '菜单', 'home': '主页'}.entries)
            FilledButton(onPressed: () => Navigator.pop(ctx, e.key), child: Text(e.value)),
        ]),
        actions: [TextButton(onPressed: () => Navigator.pop(ctx), child: const Text('取消'))],
      ),
    );
    if (pick == null) return;
    await _wifiCall('/ctl?page=$pick');
    if (mounted) setState(() => _status = '已切换到 $pick');
  }

  /// The computer address and token are already in the app, so provisioning needs no typing: the glasses get exactly
  /// what the phone uses to reach the computer.
  Future<void> _wifiProvisionPc() async {
    if (_wifiHost.isEmpty) {
      await _autoDiscover();
      if (_wifiHost.isEmpty) return;
    }
    final base = AppConfig.instance.pcBridgeUrl;
    if (base.isEmpty) {
      setState(() => _status = 'App 里还没有电脑地址，请先在设置里填写');
      return;
    }
    final key = AppConfig.instance.pcBridgeToken;
    await _wifiCall('/ctl?pc=${Uri.encodeComponent(base)}&pckey=${Uri.encodeComponent(key)}');
    if (mounted) {
      setState(() => _status = '已把电脑地址 $base 下发给眼镜');
    }
  }

  Future<void> _wifiRegisterToPc() async {
    if (_wifiHost.isEmpty) {
      await _autoDiscover();
      if (_wifiHost.isEmpty) return;
    }
    final r = await PcBridge.instance.registerGlasses({
      'name': 'TGOS-P4',
      'online': true,
      'page': _page,
      'app': _app,
      'firmware': _firmware,
      'pending': 0,
      'ip': _wifiHost,
    });
    setState(() => _status = r == 'OK' ? '已注册到电脑 ✅' : r);
  }

  Future<void> _startScan() async {
    setState(() => _scanning = true);

    // Connect straight to the known glasses address first. Their address is fixed, they are bonded with this tablet,
    // and every scan-based route was blocked by Android's scan throttle, which returns an empty list and no error.
    if (!_link.connected) {
      try {
        setState(() => _status = '正在连接眼镜 38:44:BE:09:82:0E…');
        final known = BluetoothDevice.fromId('38:44:BE:09:82:0E');
        await _connect(known);
        if (_link.connected) {
          if (mounted) setState(() => _scanning = false);
          return;
        }
      } catch (e) {
        if (mounted) setState(() => _status = '直连失败，改用扫描：$e');
      }
    }

    // A device that is already bonded with the system can be used without scanning. Scanning is throttled by Android
    // (five scans per thirty seconds per app) and MIUI returns an empty result list while throttled, which is what
    // left this page showing zero devices although the system settings could see the glasses and connect to them.
    try {
      final bonded = await FlutterBluePlus.systemDevices;
      final glasses = bonded
          .where((d) => d.platformName.toUpperCase().startsWith('TGOS'))
          .toList();
      if (glasses.isNotEmpty && !_link.connected) {
        setState(() => _status = '发现已配对眼镜，正在连接…');
        await _connect(glasses.first);
        if (mounted) setState(() => _scanning = false);
        return;
      }
    } catch (_) {}
    _scanSub?.cancel();
    _scanSub = FlutterBluePlus.scanResults.listen((r) {
      if (!mounted) return;
      // Auto-connect to the first glasses advertisement. Tapping the row depended on the list still being on screen
      // while the scan ran, which made the flow unreliable; connecting from the callback removes that race.
      if (!_link.connected && !_autoConnecting) {
        for (final sr in r) {
          final nm = sr.device.platformName.toUpperCase();
          if (nm.startsWith('TGOS')) {
            _autoConnecting = true;
            unawaited(_connect(sr.device).whenComplete(() => _autoConnecting = false));
            break;
          }
        }
      }
      setState(() {
        _status = '扫描中… 已发现 ${r.length} 个设备';
        // Keep everything the scan sees and let the wearer pick. Filtering on platformName dropped the glasses on
        // this tablet: the name arrives in the advertisement, not always in platformName, so the list stayed empty
        // even though the device was in range.
        _results = r.toList()
          ..sort((a, b) {
            final an = (a.device.platformName.toUpperCase().contains('TGOS')) ? 0 : 1;
            final bn = (b.device.platformName.toUpperCase().contains('TGOS')) ? 0 : 1;
            return an.compareTo(bn);
          });
      });
    });
    try {
      // Wait for the adapter to report on first: on Android 13+ a scan requested while the state is still
      // unknown is accepted by the system but never delivers results, which is what left the list empty.
      await FlutterBluePlus.adapterState
          .firstWhere((st) => st == BluetoothAdapterState.on)
          .timeout(const Duration(seconds: 5), onTimeout: () => BluetoothAdapterState.on);
      await _link.startScan();
    } catch (e) {
      setState(() => _status = '扫描失败：$e');
    }
    await Future<void>.delayed(const Duration(seconds: 8));
    await _link.stopScan();
    if (mounted) setState(() => _scanning = false);
  }

  Future<void> _connect(BluetoothDevice d) async {
    // Stop the scan first and try twice: a GATT connect issued while the scanner is still running comes back as
    // android-code 133 on this tablet, and the second attempt after the first one tears the link down succeeds.
    try {
      await _link.stopScan();
    } catch (_) {}
    await Future<void>.delayed(const Duration(milliseconds: 400));
    for (var attempt = 1; attempt <= 2; attempt++) {
      try {
        // MIUI rejects a bare GATT connect with android-code 133 for a device it has not bonded yet, so ask for the
        // bond first and carry on either way: a bond that is already there makes createBond return at once.
        try {
          if (attempt == 1 && !(await d.isConnected)) {
            await d.createBond().timeout(const Duration(seconds: 8));
            await Future<void>.delayed(const Duration(milliseconds: 600));
          }
        } catch (_) {}
        await _link.connect(d);
        await _link.requestState();
        if (mounted) setState(() => _status = '已连接 ${d.platformName}');
        return;
      } catch (e) {
        if (attempt == 2) {
          if (mounted) setState(() => _status = '连接失败：$e');
          return;
        }
        if (mounted) setState(() => _status = '重试连接…');
        await Future<void>.delayed(const Duration(milliseconds: 800));
      }
    }
  }

  Future<void> _find() async {
    if (!_link.connected) {
      setState(() => _status = '请先连接眼镜');
      return;
    }
    setState(() => _finding = true);
    await _link.findMe();
    setState(() => _status = '眼镜正在响铃，注意听声音；距离越近声音越清晰');
    // 查找期间持续读 RSSI，用距离变化判断走近还是走远。
    for (var i = 0; i < 40; i++) {
      await Future<void>.delayed(const Duration(milliseconds: 500));
      try {
        final r = await _link.rssiNow();
        if (!mounted) return;
        setState(() => _rssi = r);
      } catch (_) {}
    }
    if (mounted) setState(() => _finding = false);
  }

  Future<void> _registerToPc() async {
    if (!_link.connected) {
      setState(() => _status = '请先连接眼镜');
      return;
    }
    final name = _link.deviceName.isEmpty ? 'TGOS' : _link.deviceName;
    final r = await PcBridge.instance.registerGlasses({
      'name': name,
      'online': true,
      'page': _page,
      'app': _app,
      'firmware': _firmware,
      'pending': 0,
    });
    setState(() => _status = r == 'OK' ? '已注册到电脑 ✅' : r);
  }

  Future<void> _provisionPc() async {
    if (!_link.connected) {
      setState(() => _status = '请先连接眼镜');
      return;
    }
    final url = await _ask('电脑桥接地址', 'http://192.168.1.10:5001',
        initial: 'http://${''}');
    if (url == null || url.isEmpty) return;
    final key = await _ask('电脑令牌（API Key）', '可留空', initial: '');
    await _link.provisionPc(url, key ?? '');
    setState(() => _status = '电脑地址与密钥已下发；眼镜连上 WiFi 后可直接派任务');
  }

  Future<String?> _ask(String title, String hint, {String initial = ''}) {
    final c = TextEditingController(text: initial);
    return showDialog<String>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: Text(title),
        content: TextField(controller: c, decoration: InputDecoration(hintText: hint)),
        actions: [
          TextButton(onPressed: () => Navigator.pop(ctx), child: const Text('取消')),
          FilledButton(
              onPressed: () => Navigator.pop(ctx, c.text.trim()), child: const Text('确定')),
        ],
      ),
    );
  }

  Widget _deviceCard() {
    final connected = _link.connected;
    return Container(
      padding: const EdgeInsets.all(16),
      decoration: BoxDecoration(
        color: const Color(0xFFF7F7F9),
        borderRadius: BorderRadius.circular(18),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Row(
            children: [
              const Text('🕶️', style: TextStyle(fontSize: 26)),
              const SizedBox(width: 10),
              Expanded(
                child: Text(
                  connected ? _link.deviceName : '未连接眼镜',
                  style: const TextStyle(fontSize: 17, fontWeight: FontWeight.w600),
                ),
              ),
              Text(connected ? '在线' : '离线',
                  style: TextStyle(
                      color: connected ? Colors.green : Colors.grey, fontSize: 13)),
            ],
          ),
          const SizedBox(height: 8),
          Text(
            connected
                ? '页面 ${_page.isEmpty ? '-' : _page}'
                    '${_app.isEmpty ? '' : ' · 应用 $_app'}'
                    '${_firmware.isEmpty ? '' : ' · 固件 $_firmware'}'
                : '点右上角 + 扫描并连接眼镜',
            style: const TextStyle(fontSize: 12.5, color: Colors.black54),
          ),
          if (_rssi != null) ...[
            const SizedBox(height: 6),
            Text(
              '信号 $_rssi dBm · 约 ${GlassesLink.distanceMeters(_rssi!).toStringAsFixed(1)} 米',
              style: const TextStyle(fontSize: 12.5, color: Colors.black87),
            ),
          ],
          const SizedBox(height: 14),
          Center(
            child: GestureDetector(
              onTap: _find,
              child: Container(
                width: 96,
                height: 96,
                decoration: BoxDecoration(
                  color: const Color(0xFFFDE7E7),
                  borderRadius: BorderRadius.circular(26),
                ),
                child: Center(
                  child: _finding
                      ? const SizedBox(
                          width: 26, height: 26, child: CircularProgressIndicator(strokeWidth: 2.4))
                      : const Text('查找眼镜',
                          style: TextStyle(color: Color(0xFFE45B5B), fontSize: 13)),
                ),
              ),
            ),
          ),
        ],
      ),
    );
  }

  Widget _tile(IconData icon, Color color, String title, VoidCallback onTap) {
    return ListTile(
      leading: CircleAvatar(backgroundColor: color, child: Icon(icon, color: Colors.white, size: 20)),
      title: Text(title, style: const TextStyle(fontSize: 15)),
      trailing: const Icon(Icons.chevron_right, color: Colors.black26),
      onTap: onTap,
    );
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(
        title: const Text('穿戴设备', style: TextStyle(fontSize: 22, fontWeight: FontWeight.w600)),
        actions: [
          IconButton(
            icon: Icon(_scanning ? Icons.bluetooth_searching : Icons.add_circle_outline),
            tooltip: '扫描眼镜',
            onPressed: _openSetupWizard,
          ),
        ],
      ),
      body: ListView(
        padding: const EdgeInsets.fromLTRB(16, 4, 16, 24),
        children: [
          _deviceCard(),
          const SizedBox(height: 8),
          if (_status.isNotEmpty)
            Padding(
              padding: const EdgeInsets.symmetric(vertical: 6),
              child: Text(_status,
                  style: const TextStyle(fontSize: 12.5, color: Colors.black54)),
            ),
          if (_results.isNotEmpty)
            Card(
              child: Column(
                children: _results
                    .map((r) => ListTile(
                          title: Text(r.device.platformName.isEmpty
                              ? r.device.remoteId.toString()
                              : r.device.platformName),
                          subtitle: Text('${r.rssi} dBm · 约 '
                              '${GlassesLink.distanceMeters(r.rssi).toStringAsFixed(1)} 米'),
                          trailing: const Icon(Icons.link),
                          onTap: () => _connect(r.device),
                        ))
                    .toList(),
              ),
            ),
          const SizedBox(height: 8),
          _tile(Icons.wifi, Colors.teal, _wifiHost.isEmpty ? '网络控制（Wi-Fi）' : '网络控制 · $_wifiHost',
            () => _wifiDialog()),
        _tile(Icons.notifications_none, const Color(0xFF4A90E2), '通知中心',
            () => _wifiCall('/ctl?page=notify')),
        _tile(Icons.smart_toy, Colors.teal, '眼镜 AI 设置', _openAiScreen),
        _tile(Icons.apps, const Color(0xFF4A90E2), '应用管理', _openAppsScreen),
        _tile(Icons.gesture, const Color(0xFF7B61FF), '远程手势与页面', _wifiGestureDialog),
        _tile(Icons.photo_camera, const Color(0xFFB45309), '眼镜相机',
            () => Navigator.of(context).push(MaterialPageRoute(
                  builder: (_) => GlassesCameraScreen(host: _wifiHost),
                ))),
        _tile(Icons.cast, const Color(0xFF6A4CFF), '屏幕镜像',
            () => Navigator.of(context).push(MaterialPageRoute(
                  builder: (_) => GlassesMirrorScreen(host: _wifiHost),
                ))),
          const Divider(height: 24),
          _tile(Icons.computer, Colors.teal, '把眼镜注册到电脑', _wifiRegisterToPc),
          _tile(Icons.key, Colors.orange, '下发电脑地址与密钥', _wifiProvisionPc),
        ],
      ),
    );
  }
}
