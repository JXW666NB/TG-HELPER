import 'package:path_provider/path_provider.dart';
import 'package:flutter/services.dart';
import 'dart:typed_data';
import 'dart:ui' as ui;
import 'dart:io';
import 'dart:async';
import 'dart:convert';

import 'package:flutter/material.dart';
import 'package:http/http.dart' as http;

/// Secondary screens for the glasses. Each one is a full page rather than a dialog, because the wearer stays in the
/// screen while doing several things: provisioning a network, managing applications, pairing.

class GlassesHttp {
  GlassesHttp(this.host);

  /// Token issued when the wearer paired. The glasses refuse control requests without it, so every call that acts on
  /// the device is rewritten to carry it. Kept for the session; a restart re-pairs.
  static String token = '';

  /// One client for the whole instance: a fresh connection per frame is what capped the mirror at a few
  /// frames per second (measured 114 ms per request, 27 ms once the TCP handshake is amortised).
  final http.Client _client = http.Client();

  final String host;

  Uri _u(String path) {
    var p = path;
    if (token.isNotEmpty && p.startsWith('/ctl') && !p.contains('tk=')) {
      p = p.contains('?') ? '$p&tk=$token' : '$p?tk=$token';
    }
    return Uri.parse('http://$host$p');
  }

  Future<Map<String, dynamic>?> get(String path) async {
    try {
      final r = await http.get(_u(path)).timeout(const Duration(seconds: 10));
      return jsonDecode(utf8.decode(r.bodyBytes)) as Map<String, dynamic>;
    } catch (_) {
      return null;
    }
  }

  /// Raw bytes from the glasses. The panel sends its framebuffer as RGB565, so the mirror needs bytes and not JSON.
  Future<Uint8List?> getBytes(String path) async {
    try {
      final r = await _client.get(_u(path)).timeout(const Duration(seconds: 5));
      if (r.statusCode != 200) return null;
      return r.bodyBytes;
    } catch (_) {
      return null;
    }
  }

  Future<Map<String, dynamic>?> postJson(String path, Map<String, dynamic> body) async {
    try {
      final r = await http
          .post(_u(path), headers: {'Content-Type': 'application/json'}, body: jsonEncode(body))
          .timeout(const Duration(seconds: 15));
      final text = utf8.decode(r.bodyBytes);
      try {
        return jsonDecode(text) as Map<String, dynamic>;
      } catch (_) {
        return {'raw': text};
      }
    } catch (_) {
      return null;
    }
  }

  /// The glasses' provisioning portal parses a form body (ssid=..&pass=..), not JSON: its field() helper walks
  /// '&'-separated segments. Sending JSON there produced an empty SSID and the portal answered "no network selected",
  /// so nothing was ever stored.
  Future<Map<String, dynamic>?> postForm(String path, Map<String, String> fields) async {
    try {
      final r = await http
          .post(_u(path),
              headers: {'Content-Type': 'application/x-www-form-urlencoded'}, body: fields)
          .timeout(const Duration(seconds: 20));
      final text = utf8.decode(r.bodyBytes);
      return {'ok': r.statusCode == 200 ? 1 : 0, 'raw': text};
    } catch (_) {
      return null;
    }
  }

  Future<http.Response?> postBytes(String path, List<int> bytes) async {
    try {
      return await http
          .post(_u(path), headers: {'Content-Type': 'application/octet-stream'}, body: bytes)
          .timeout(const Duration(seconds: 30));
    } catch (_) {
      return null;
    }
  }
}

/// Wi-Fi provisioning: the phone tells the glasses which network to join. The glasses report what they already have
/// stored, and the wearer can enter a new one.
class GlassesProvisionScreen extends StatefulWidget {
  const GlassesProvisionScreen({super.key, required this.host});

  final String host;

  @override
  State<GlassesProvisionScreen> createState() => _GlassesProvisionScreenState();
}

class _GlassesProvisionScreenState extends State<GlassesProvisionScreen> {
  late final GlassesHttp _api = GlassesHttp(widget.host);
  DateTime lastFrame = DateTime.fromMillisecondsSinceEpoch(0);
  final TextEditingController _ssid = TextEditingController();
  final TextEditingController _pass = TextEditingController();
  List<Map<String, dynamic>> _saved = [];
  bool _busy = false;
  String _msg = '';

  @override
  void initState() {
    super.initState();
    _loadSaved();
  }

  Future<void> _loadSaved() async {
    final j = await _api.get('/netlist');
    if (!mounted) return;
    final list = (j?['networks'] as List?) ?? const [];
    setState(() {
      _saved = list.map((e) => Map<String, dynamic>.from(e as Map)).toList();
    });
  }

  Future<void> _send() async {
    if (_ssid.text.trim().isEmpty) return;
    setState(() {
      _busy = true;
      _msg = '正在下发…';
    });
    final j = await _api.postJson('/save', {'ssid': _ssid.text.trim(), 'pass': _pass.text});
    if (!mounted) return;
    setState(() {
      _busy = false;
      _msg = j == null ? '下发失败：眼镜无响应' : '已下发，眼镜将尝试连接 ${_ssid.text.trim()}';
    });
    await _loadSaved();
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text('配网')),
      body: ListView(
        padding: const EdgeInsets.all(16),
        children: [
          const Text('眼镜已保存的网络', style: TextStyle(fontWeight: FontWeight.w600)),
          const SizedBox(height: 8),
          if (_saved.isEmpty)
            const Text('（无）', style: TextStyle(color: Colors.grey))
          else
            for (final n in _saved)
              ListTile(
                dense: true,
                leading: const Icon(Icons.wifi),
                title: Text('${n['ssid'] ?? ''}'),
                subtitle: Text('密码长度 ${n['pass_len'] ?? 0}'),
                trailing: TextButton(
                  onPressed: () {
                    setState(() => _ssid.text = '${n['ssid'] ?? ''}');
                  },
                  child: const Text('填入'),
                ),
              ),
          const SizedBox(height: 16),
          const Divider(),
          const SizedBox(height: 8),
          const Text('下发新网络', style: TextStyle(fontWeight: FontWeight.w600)),
          const SizedBox(height: 8),
          TextField(controller: _ssid, decoration: const InputDecoration(labelText: 'Wi-Fi 名称 SSID')),
          const SizedBox(height: 8),
          TextField(
            controller: _pass,
            obscureText: true,
            decoration: const InputDecoration(labelText: '密码（开放网络可留空）'),
          ),
          const SizedBox(height: 16),
          FilledButton(
            onPressed: _busy ? null : _send,
            child: Text(_busy ? '下发中…' : '下发到眼镜'),
          ),
          const SizedBox(height: 12),
          if (_msg.isNotEmpty) Text(_msg),
        ],
      ),
    );
  }
}

/// Application management: list what the glasses have, open one, inspect it, install a package, or uninstall.
class GlassesAppsScreen extends StatefulWidget {
  const GlassesAppsScreen({super.key, required this.host});

  final String host;

  @override
  State<GlassesAppsScreen> createState() => _GlassesAppsScreenState();
}

class _GlassesAppsScreenState extends State<GlassesAppsScreen> {
  late final GlassesHttp _api = GlassesHttp(widget.host);
  List<String> _apps = [];
  bool _busy = false;
  String _msg = '';

  @override
  void initState() {
    super.initState();
    _refresh();
  }

  Future<void> _refresh() async {
    final j = await _api.get('/ctl?apps=1');
    if (!mounted) return;
    setState(() {
      final raw = (j?['apps'] ?? '').toString();
      _apps = raw.split(',').where((e) => e.trim().isNotEmpty).map((e) => e.trim()).toList();
    });
  }

  Future<void> _open(String id) async {
    setState(() => _msg = '正在打开 $id…');
    final j = await _api.get('/ctl?app=$id');
    if (!mounted) return;
    setState(() => _msg = j == null ? '打开失败' : '已请求打开 $id');
  }

  Future<void> _detail(String id) async {
    final j = await _api.get('/ctl?appinfo=$id');
    if (!mounted) return;
    await showDialog<void>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: Text(id),
        content: SingleChildScrollView(
          child: Text(j == null ? '眼镜没有返回该应用的详情' : const JsonEncoder.withIndent('  ').convert(j)),
        ),
        actions: [TextButton(onPressed: () => Navigator.pop(ctx), child: const Text('关闭'))],
      ),
    );
  }

  Future<void> _uninstall(String id) async {
    final ok = await showDialog<bool>(
      context: context,
      builder: (ctx) => AlertDialog(
        title: Text('卸载 $id？'),
        content: const Text('这会把应用从眼镜的存储中删除。'),
        actions: [
          TextButton(onPressed: () => Navigator.pop(ctx, false), child: const Text('取消')),
          FilledButton(onPressed: () => Navigator.pop(ctx, true), child: const Text('卸载')),
        ],
      ),
    );
    if (ok != true) return;
    setState(() => _msg = '正在卸载 $id…');
    // The glasses take the id as a query parameter on a POST, not as a JSON body: the handler reads ?id= and
    // answers {"ok":0,"error":"missing id"} for a body.
    final j = await _api.postForm('/uninstall?id=${Uri.encodeComponent(id)}', const {});
    if (!mounted) return;
    setState(() => _msg = j == null ? '卸载失败：眼镜无响应' : (j['ok'] == 1 ? '已卸载 $id' : '卸载失败：${j['error'] ?? j['raw'] ?? ''}'));
    await _refresh();
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(
        title: const Text('应用管理'),
        actions: [
          IconButton(onPressed: _refresh, icon: const Icon(Icons.refresh)),
        ],
      ),
      body: ListView(
        children: [
          if (_msg.isNotEmpty)
            Padding(
              padding: const EdgeInsets.fromLTRB(16, 12, 16, 0),
              child: Text(_msg, style: const TextStyle(fontSize: 12)),
            ),
          for (final id in _apps)
            ListTile(
              leading: const Icon(Icons.apps),
              title: Text(id),
              subtitle: const Text('点击右侧图标操作'),
              trailing: Row(
                mainAxisSize: MainAxisSize.min,
                children: [
                  IconButton(tooltip: '打开', icon: const Icon(Icons.play_arrow), onPressed: () => _open(id)),
                  IconButton(tooltip: '详情', icon: const Icon(Icons.info_outline), onPressed: () => _detail(id)),
                  IconButton(
                    tooltip: '卸载',
                    icon: const Icon(Icons.delete_outline, color: Colors.redAccent),
                    onPressed: () => _uninstall(id),
                  ),
                ],
              ),
            ),
          const SizedBox(height: 24),
          if (_apps.isEmpty) const Center(child: Text('眼镜没有报告应用')),
        ],
        padding: const EdgeInsets.only(bottom: 24),
      ),
    );
  }
}

/// Pairing screen: the code shown on the glasses has to come from the wearer, so a stranger with the app cannot take
/// control of the glasses just by being on the same network.
class GlassesPairScreen extends StatefulWidget {
  const GlassesPairScreen({super.key, required this.host, this.onPaired});

  final String host;
  final ValueChanged<String>? onPaired;

  @override
  State<GlassesPairScreen> createState() => _GlassesPairScreenState();
}

class _GlassesPairScreenState extends State<GlassesPairScreen> {
  late final GlassesHttp _api = GlassesHttp(widget.host);
  final TextEditingController _code = TextEditingController();
  String _msg = '在眼镜上打开「配对」，把屏幕上显示的 6 位数字填进来';
  bool _busy = false;

  Future<void> _pair() async {
    final code = _code.text.trim();
    if (code.isEmpty) return;
    setState(() {
      _busy = true;
      _msg = '正在配对…';
    });
    final j = await _api.postJson('/pair', {'code': code});
    if (!mounted) return;
    setState(() {
      _busy = false;
      if (j == null) {
        _msg = '配对失败：眼镜无响应';
      } else if (j['ok'] == 1) {
        GlassesHttp.token = '${j['token'] ?? ''}';
        _msg = '配对成功，已保存令牌';
        widget.onPaired?.call('${j['token'] ?? ''}');
      } else {
        _msg = '配对失败：${j['error'] ?? '配对码不正确'}';
      }
    });
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text('连接配对')),
      body: Padding(
        padding: const EdgeInsets.all(20),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.stretch,
          children: [
            Text(_msg),
            const SizedBox(height: 20),
            TextField(
              controller: _code,
              keyboardType: TextInputType.number,
              decoration: const InputDecoration(labelText: '眼镜上显示的配对码', counterText: ''),
              maxLength: 8,
            ),
            const SizedBox(height: 16),
            FilledButton(
              onPressed: _busy ? null : _pair,
              child: Text(_busy ? '配对中…' : '配对'),
            ),
          ],
        ),
      ),
    );
  }
}

/// One entry for a unit that has never been used.
///
/// The first boot of the glasses has no network at all, so a screen that needs their LAN address cannot provision
/// anything. The glasses therefore publish their own access point, and this wizard walks the wearer through it:
/// join TGOS-Setup, hand over the home network, and finish with pairing.
class GlassesSetupWizard extends StatefulWidget {
  const GlassesSetupWizard({super.key, this.onFinished});

  final ValueChanged<String>? onFinished;

  @override
  State<GlassesSetupWizard> createState() => _GlassesSetupWizardState();
}

class _GlassesSetupWizardState extends State<GlassesSetupWizard> {
  static const String apSsid = 'TGOS-Setup';
  static const String apPass = 'tgos1234';
  static const String apHost = '192.168.4.1';

  final TextEditingController _ssid = TextEditingController();
  final TextEditingController _pass = TextEditingController();
  final TextEditingController _code = TextEditingController();
  final GlassesHttp _ap = GlassesHttp(apHost);

  int _step = 1;
  bool _busy = false;
  String _msg = '';
  String _homeHost = '';

  Future<void> _checkAp() async {
    setState(() {
      _busy = true;
      _msg = '正在确认已连上眼镜的配置热点…';
    });
    final j = await _ap.get('/netlist');
    if (!mounted) return;
    setState(() {
      _busy = false;
      if (j == null) {
        _msg = '没有找到眼镜。请先在系统 Wi-Fi 里连接「$apSsid」（密码 $apPass）';
      } else {
        _step = 2;
        _msg = '已连上眼镜的配置热点';
      }
    });
  }

  Future<void> _sendWifi() async {
    if (_ssid.text.trim().isEmpty) return;
    setState(() {
      _busy = true;
      _msg = '正在把 Wi-Fi 交给眼镜…';
    });
    final j = await _ap.postForm('/save', {'ssid': _ssid.text.trim(), 'pass': _pass.text});
    if (!mounted) return;
    setState(() {
      _busy = false;
      if (j == null) {
        _msg = '下发失败：眼镜没有响应';
      } else {
        _step = 3;
        _msg = '已下发。眼镜正在加入「${_ssid.text.trim()}」，请把手机也切回这个 Wi-Fi';
      }
    });
  }

  Future<void> _findOnHome() async {
    setState(() {
      _busy = true;
      _msg = '正在家用网络上寻找眼镜…';
    });
    for (var i = 0; i < 6; i++) {
      final host = await _broadcastOnce();
      if (host != null) {
        if (!mounted) return;
        // Ask the glasses to show a code now. Until this existed the wizard told the wearer to read a code off the
        // panel that nothing had ever asked the glasses to display.
        await GlassesHttp(host).get('/ctl?paircode=1');
        if (!mounted) return;
        setState(() {
          _busy = false;
          _homeHost = host;
          _step = 4;
          _msg = '眼镜已显示配对码，请照屏幕输入';
        });
        return;
      }
      await Future<void>.delayed(const Duration(seconds: 3));
    }
    if (!mounted) return;
    setState(() {
      _busy = false;
      _msg = '还没有找到。确认手机已切回家用 Wi-Fi，然后重试';
    });
  }

  Future<String?> _broadcastOnce() async {
    RawDatagramSocket? sock;
    try {
      sock = await RawDatagramSocket.bind(InternetAddress.anyIPv4, 0);
      sock.broadcastEnabled = true;
      final done = Completer<String?>();
      sock.listen((e) {
        if (e != RawSocketEvent.read) return;
        final dg = sock!.receive();
        if (dg == null) return;
        final t = utf8.decode(dg.data, allowMalformed: true);
        if (t.contains('"tgos"') && !done.isCompleted) done.complete(dg.address.address);
      });
      for (var i = 0; i < 3; i++) {
        sock.send(utf8.encode('TGOS-DISCOVER'), InternetAddress('255.255.255.255'), 9999);
        final got = await done.future.timeout(const Duration(milliseconds: 1500), onTimeout: () => null);
        if (got != null) return got;
      }
      return null;
    } catch (_) {
      return null;
    } finally {
      sock?.close();
    }
  }

  Future<void> _pair() async {
    final code = _code.text.trim();
    if (code.isEmpty || _homeHost.isEmpty) return;
    setState(() {
      _busy = true;
      _msg = '正在配对…';
    });
    final j = await GlassesHttp(_homeHost).postJson('/pair', {'code': code});
    if (!mounted) return;
    setState(() {
      _busy = false;
      if (j != null && j['ok'] == 1) {
        GlassesHttp.token = '${j['token'] ?? ''}';
        _msg = '配对完成';
        widget.onFinished?.call(_homeHost);
      } else {
        _msg = '配对失败：${j?['error'] ?? '配对码不正确'}';
      }
    });
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text('配网与配对')),
      body: ListView(
        padding: const EdgeInsets.all(20),
        children: [
          _stepTile(1, '连接眼镜的配置热点',
              '在系统 Wi-Fi 里加入「$apSsid」，密码 $apPass，然后点下面的按钮',
              _step == 1
                  ? FilledButton(onPressed: _busy ? null : _checkAp, child: Text(_busy ? '检查中…' : '我已连接，继续'))
                  : null),
          _stepTile(2, '把家里的 Wi-Fi 交给眼镜', '眼镜会用这组信息连上家里的网络', _step == 2
              ? Column(children: [
                  TextField(controller: _ssid, decoration: const InputDecoration(labelText: 'Wi-Fi 名称')),
                  TextField(
                      controller: _pass,
                      obscureText: true,
                      decoration: const InputDecoration(labelText: 'Wi-Fi 密码')),
                  const SizedBox(height: 8),
                  FilledButton(onPressed: _busy ? null : _sendWifi, child: Text(_busy ? '下发中…' : '下发')),
                ])
              : null),
          _stepTile(3, '切回家用 Wi-Fi 并寻找眼镜', '手机也连到同一个家用网络，然后点下面的按钮', _step == 3
              ? FilledButton(onPressed: _busy ? null : _findOnHome, child: Text(_busy ? '寻找中…' : '开始寻找'))
              : null),
          _stepTile(4, '配对', '把眼镜屏幕上的 6 位数字填进来，之后就不再需要配对', _step == 4
              ? Column(children: [
                  TextField(
                      controller: _code,
                      keyboardType: TextInputType.number,
                      decoration: const InputDecoration(labelText: '眼镜上的配对码')),
                  TextButton(
                    onPressed: _homeHost.isEmpty
                        ? null
                        : () async {
                            await GlassesHttp(_homeHost).get('/ctl?paircode=1');
                            if (mounted) setState(() => _msg = '已让眼镜重新显示配对码');
                          },
                    child: const Text('眼镜上没有显示？点这里重新显示'),
                  ),
                  const SizedBox(height: 8),
                  FilledButton(onPressed: _busy ? null : _pair, child: Text(_busy ? '配对中…' : '完成配对')),
                ])
              : null),
          const SizedBox(height: 16),
          if (_msg.isNotEmpty) Text(_msg, style: TextStyle(color: Colors.grey[700])),
        ],
      ),
    );
  }

  Widget _stepTile(int index, String title, String hint, Widget? action) {
    final done = _step > index;
    return Card(
      margin: const EdgeInsets.only(bottom: 12),
      child: Padding(
        padding: const EdgeInsets.all(12),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            Row(children: [
              CircleAvatar(
                radius: 12,
                backgroundColor: done ? Colors.green : Colors.grey[400],
                child: Text('$index', style: const TextStyle(fontSize: 12, color: Colors.white)),
              ),
              const SizedBox(width: 8),
              Expanded(child: Text(title, style: const TextStyle(fontWeight: FontWeight.w600))),
            ]),
            const SizedBox(height: 6),
            Text(hint, style: TextStyle(fontSize: 12, color: Colors.grey[600])),
            if (action != null) ...[const SizedBox(height: 8), action],
          ],
        ),
      ),
    );
  }
}

/// The assistant's key, endpoint and model, handed to the glasses from the phone.
///
/// Typing them into the device was not an option, and asking whoever built the firmware to hardcode a key is worse:
/// the wearer already has these values in the phone application.
class GlassesAiScreen extends StatefulWidget {
  const GlassesAiScreen({super.key, required this.host});

  final String host;

  @override
  State<GlassesAiScreen> createState() => _GlassesAiScreenState();
}

class _GlassesAiScreenState extends State<GlassesAiScreen> {
  late final GlassesHttp _api = GlassesHttp(widget.host);
  final TextEditingController _key = TextEditingController();
  final TextEditingController _base = TextEditingController(text: 'https://api.deepseek.com');
  final TextEditingController _model = TextEditingController(text: 'deepseek-flash');
  bool _busy = false;
  String _msg = '';

  Future<void> _load() async {
    final j = await _api.get('/ctl');
    if (!mounted || j == null) return;
    final ai = j['ai'];
    if (ai is Map) {
      if ((ai['base'] ?? '').toString().isNotEmpty) _base.text = ai['base'].toString();
      if ((ai['model'] ?? '').toString().isNotEmpty) _model.text = ai['model'].toString();
      setState(() => _msg = (ai['key_set'] == true || ai['key_set'] == 1)
          ? '眼镜已有一个 API key，可覆盖'
          : '眼镜还没有 API key');
    }
  }

  @override
  void initState() {
    super.initState();
    _load();
  }

  Future<void> _push() async {
    if (widget.host.isEmpty) {
      setState(() => _msg = '还没有眼镜地址，请先在穿戴设备页搜索并连接眼镜');
      return;
    }
    setState(() {
      _busy = true;
      _msg = '正在下发…';
    });
    // Report what actually happened. Silently claiming success looked exactly like "the glasses did not react".
    final failed = <String>[];
    final key = _key.text.trim();
    if (key.isNotEmpty && await _api.get('/ctl?aitkey=${Uri.encodeComponent(key)}') == null) {
      failed.add('API Key');
    }
    final base = _base.text.trim();
    if (base.isNotEmpty && await _api.get('/ctl?aibase=${Uri.encodeComponent(base)}') == null) {
      failed.add('Base URL');
    }
    final model = _model.text.trim();
    if (model.isNotEmpty && await _api.get('/ctl?aimodel=${Uri.encodeComponent(model)}') == null) {
      failed.add('模型名');
    }
    if (!mounted) return;
    setState(() {
      _busy = false;
      if (failed.isEmpty) {
        _msg = '已下发成功：眼镜下次提问就会用这组配置';
        _key.clear();
      } else {
        _msg = '下发失败（${failed.join("、")}）：连不上眼镜 ${widget.host}';
      }
    });
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text('眼镜 AI 设置')),
      body: ListView(
        padding: const EdgeInsets.all(20),
        children: [
          Text(_msg, style: TextStyle(color: Colors.grey[700])),
          const SizedBox(height: 16),
          TextField(
            controller: _key,
            obscureText: true,
            decoration: const InputDecoration(labelText: 'API Key', hintText: '留空则不修改'),
          ),
          const SizedBox(height: 12),
          TextField(
            controller: _base,
            decoration: const InputDecoration(labelText: 'Base URL'),
          ),
          const SizedBox(height: 12),
          TextField(
            controller: _model,
            decoration: const InputDecoration(labelText: '模型名'),
          ),
          const SizedBox(height: 20),
          FilledButton(
            onPressed: _busy ? null : _push,
            child: Text(_busy ? '下发中…' : '下发到眼镜'),
          ),
        ],
      ),
    );
  }
}

/// Mirror + remote control in one screen.
///
/// The glasses serve /shot.raw (160x80 RGB565 little-endian, 25600 bytes). The page polls it a few times a second and
/// paints it; the area below is a touch pad where a swipe sends the matching gesture, and swiping the picture itself
/// does the same. Watching and driving therefore need no page switch.
class GlassesMirrorScreen extends StatefulWidget {
  const GlassesMirrorScreen({super.key, required this.host, this.fps = 30});
  final String host;
  final int fps;

  @override
  State<GlassesMirrorScreen> createState() => _GlassesMirrorScreenState();
}

class _GlassesMirrorScreenState extends State<GlassesMirrorScreen> {
  late final GlassesHttp _api = GlassesHttp(widget.host);
  Timer? _timer;
  ui.Image? _frame;
  int _ok = 0;
  int _fail = 0;
  bool _busy = false;
  String? _last;
  final Uint8List _rgba = Uint8List(160 * 80 * 4);
  /// Jitter buffer: frames are produced in bursts (the host link delivers them that way) but shown at a steady
  /// cadence. Without this the picture freezes for ~90 ms and then jumps, which is the "stutter then smooth" the wearer
  /// kept reporting even when the average frame rate was fine.
  final List<Uint8List> _jitter = [];
  Timer? _paintTimer;
  static const int _jitterTarget = 4;
  bool _painting = false;
  bool _dirty = false;
  /// Datagrams are folded into this buffer; it is copied into the display buffer only when a frame is painted, so a
  /// repaint never reads bytes that are being changed underneath it (that produced torn horizontal lines).
  final Uint8List _pending = Uint8List(160 * 80 * 4);
  final Uint8List _raw = Uint8List(160 * 80);
  int _have = 0;
  int _seq = -1;

  void _convertFull() {
    for (var i = 0; i < 12800; i++) {
      final v = _raw[i];
      final r3 = (v >> 5) & 0x07;
      final g3 = (v >> 2) & 0x07;
      final b2 = v & 0x03;
      final i4 = i * 4;
      _pending[i4] = (r3 << 5) | (r3 << 2) | (r3 >> 1);
      _pending[i4 + 1] = (g3 << 5) | (g3 << 2) | (g3 >> 1);
      _pending[i4 + 2] = (b2 << 6) | (b2 << 4) | (b2 << 2) | b2;
      _pending[i4 + 3] = 255;
    }
  }

  /// Paint the persistent RGBA buffer. Only changed rows were rewritten into it, so the per-frame CPU cost is a few
  /// hundred pixels rather than the whole panel.
  Future<void> _paintRgba() async {
    final done = Completer<void>();
    ui.decodeImageFromPixels(_rgba, 160, 80, ui.PixelFormat.rgba8888, (img) {
      if (mounted) {
        setState(() {
          _frame = img;
          _ok++;
        });
      }
      done.complete();
    });
    await done.future;
  }

  /// 锁屏后继续接收：切到前台服务，并持有 CPU/Wi-Fi 唤醒锁。
  static const MethodChannel _bgChannel = MethodChannel('tg.bg');
  static Future<void> _setBackgroundLink(bool on) async {
    try {
      await _bgChannel.invokeMethod<void>('set', {'action': on ? 'start' : 'stop'});
    } catch (_) {}
  }

  @override
  void initState() {
    super.initState();
    _setBackgroundLink(true);
    // One connection, many frames. The glasses run a plain TCP stream on port 8090 and only start pushing while a
    // viewer is attached, so opening this page is what switches the mirror on and closing it switches it off.
    _connectStream();
    _paintTimer = Timer.periodic(const Duration(milliseconds: 33), (_) {
      if (_painting || !_dirty || !mounted) return;
      _dirty = false;
      _rgba.setRange(0, _rgba.length, _pending);
      _painting = true;
      _paintRgba().whenComplete(() => _painting = false);
    });
  }

  /// UDP mirror with no buffer at all: every datagram is folded into the picture immediately, and painting is rate
  /// limited. A frame that cannot be shown in time is dropped instead of queued, so the display always shows the
  /// freshest state and never tries to catch up.
  Future<void> _connectStream() async {
    Timer? keepalive;
    RawDatagramSocket? sock;
    while (mounted) {
      try {
        sock = await RawDatagramSocket.bind(InternetAddress.anyIPv4, 0);
        final target = InternetAddress(widget.host);
        void ping() => sock?.send(utf8.encode('start'), target, 8091);
        ping();
        keepalive = Timer.periodic(const Duration(milliseconds: 250), (_) => ping());
        sock.listen((event) {
          if (event != RawSocketEvent.read) return;
          final dg = sock?.receive();
          if (dg == null) return;
          final d = dg.data;
          if (d.length < 2) return;
          if (d[0] == 0x03 && d.length > 3) {
            // Whole frame: [0x03][seq][chunk][1280 bytes]. Painted only when all chunks of one seq arrived, so a
            // lost datagram costs one frame instead of leaving stale rows behind.
            final seq = d[1];
            final ci = d[2];
            if (seq != _seq) { _seq = seq; _have = 0; }
            final off = ci * 1280;
            final len = d.length - 3;
            if (ci < 10 && off + len <= 12800) {
              _raw.setRange(off, off + len, d, 3);
              _have |= 1 << ci;
              if (_have == 0x3FF) {
                _convertFull();
                _dirty = true;
              }
            }
          }
        });
        while (mounted) {
          await Future<void>.delayed(const Duration(milliseconds: 250));
        }
      } catch (_) {
        // retry below
      } finally {
        keepalive?.cancel();
        keepalive = null;
        sock?.close();
        sock = null;
      }
      await Future<void>.delayed(const Duration(seconds: 1));
    }
  }

  Future<void> _paint(Uint8List bytes) async {
    final rgba = Uint8List(160 * 80 * 4);
    for (var i = 0; i < 160 * 80; i++) {
      final v = bytes[i];   // RGB332: RRRGGGBB
      final r3 = (v >> 5) & 0x07;
      final g3 = (v >> 2) & 0x07;
      final b2 = v & 0x03;
      rgba[i * 4] = (r3 << 5) | (r3 << 2) | (r3 >> 1);
      rgba[i * 4 + 1] = (g3 << 5) | (g3 << 2) | (g3 >> 1);
      rgba[i * 4 + 2] = (b2 << 6) | (b2 << 4) | (b2 << 2) | b2;
      rgba[i * 4 + 3] = 255;
    }
    final done = Completer<void>();
    ui.decodeImageFromPixels(rgba, 160, 80, ui.PixelFormat.rgba8888, (img) {
      if (mounted) {
        setState(() {
          _frame = img;
          _ok++;
        });
      }
      done.complete();
    });
    await done.future;
  }

  Future<void> _loop() async {
    while (mounted) {
      await _tick();
      await Future<void>.delayed(Duration(milliseconds: (1000 / widget.fps).round()));
    }
  }

  Future<void> _tick() async {
    if (!mounted) return;
    final bytes = await _api.getBytes('/shot.raw');
    if (!mounted) return;
    if (bytes == null || bytes.length < 25600) {
      setState(() => _fail++);
      return;
    }
    final rgba = Uint8List(160 * 80 * 4);
    for (var i = 0; i < 160 * 80; i++) {
      final v = bytes[i * 2] | (bytes[i * 2 + 1] << 8);
      final r5 = (v >> 11) & 0x1F;
      final g6 = (v >> 5) & 0x3F;
      final b5 = v & 0x1F;
      rgba[i * 4] = (r5 << 3) | (r5 >> 2);
      rgba[i * 4 + 1] = (g6 << 2) | (g6 >> 4);
      rgba[i * 4 + 2] = (b5 << 3) | (b5 >> 2);
      rgba[i * 4 + 3] = 255;
    }
    final done = Completer<void>();
    ui.decodeImageFromPixels(rgba, 160, 80, ui.PixelFormat.rgba8888, (img) {
      if (mounted) {
        setState(() {
          _frame = img;
          _ok++;
        });
      }
      done.complete();
    });
    await done.future;
  }

  void _swipe(String g) {
    _api.get('/ctl?gesture=$g');
    if (mounted) setState(() => _last = g);
  }

  Widget _gestureSurface(Widget child, {bool tapEnabled = false}) {
    return GestureDetector(
      behavior: HitTestBehavior.opaque,
      onTap: tapEnabled ? () => _swipe('forward') : null,
      onHorizontalDragEnd: (d) {
        final v = d.primaryVelocity ?? 0;
        if (v < -100) _swipe('left');
        if (v > 100) _swipe('right');
      },
      onVerticalDragEnd: (d) {
        final v = d.primaryVelocity ?? 0;
        if (v < -100) _swipe('up');
        if (v > 100) _swipe('down');
      },
      child: child,
    );
  }

  @override
  void dispose() {
    _setBackgroundLink(false);
    _timer?.cancel();
    _paintTimer?.cancel();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      backgroundColor: const Color(0xFF0B0F14),
      appBar: AppBar(
        backgroundColor: const Color(0xFF0B0F14),
        foregroundColor: Colors.white,
        title: const Text('镜像与手势'),
        actions: [
          Center(
            child: Padding(
              padding: const EdgeInsets.only(right: 14),
              child: Text('${_ok}帧 / ${_fail}失败',
                  style: const TextStyle(fontSize: 12, color: Colors.white54)),
            ),
          ),
        ],
      ),
      body: _layout(),
    );
  }

  Widget _mirror({EdgeInsets margin = const EdgeInsets.fromLTRB(10, 8, 10, 4), bool fill = false}) {
    return Container(
      margin: margin,
      decoration: BoxDecoration(
        borderRadius: BorderRadius.circular(fill ? 0 : 12),
        border: Border.all(color: fill ? Colors.transparent : Colors.white24),
      ),
      clipBehavior: Clip.antiAlias,
      child: Container(
        color: Colors.black,
        // SizedBox.expand gives the RawImage tight constraints; a Centre passes loose ones and the picture then
        // stays at its intrinsic 160x80 logical size - a stamp in the middle of the screen.
        child: _frame == null
            ? const Center(child: Text('正在连接眼镜…', style: TextStyle(color: Colors.grey)))
            : SizedBox.expand(
                child: RawImage(
                  image: _frame,
                  fit: fill ? BoxFit.fitHeight : BoxFit.contain,
                  filterQuality: FilterQuality.none,
                ),
              ),
      ),
    );
  }

  /// Two layouts, chosen by orientation.
  ///
  /// Landscape: the picture fills the screen and is itself the touch surface - the wearer holds the tablet like a
  /// remote and swipes the panel. Portrait: the picture sits on top with a large touch pad below it, so nothing is
  /// hidden behind a hand while the device is held upright.
  Widget _layout() {
    final landscape = MediaQuery.of(context).orientation == Orientation.landscape;
    if (landscape) {
      return _gestureSurface(_mirror(margin: EdgeInsets.zero, fill: true), tapEnabled: true);
    }
    return Column(
      children: [
        Expanded(flex: 5, child: _gestureSurface(_mirror(), tapEnabled: true)),
        Expanded(flex: 4, child: _gestureSurface(_pad())),
      ],
    );
  }

  void _page(String name) {
    _api.get('/ctl?page=$name');
    if (mounted) setState(() => _last = 'page=$name');
  }

  Widget _pad() {
    final label = _last == null ? '点按钮，或在画面/下方滑动' : '已发送：$_last';
    Widget key(IconData icon, String gesture, String tip, {VoidCallback? onTap}) {
      return Expanded(
        child: InkWell(
          onTap: onTap ?? () => _swipe(gesture),
          borderRadius: BorderRadius.circular(12),
          child: Container(
            height: 66,
            margin: const EdgeInsets.symmetric(horizontal: 3),
            decoration: BoxDecoration(color: Colors.white10, borderRadius: BorderRadius.circular(12)),
            child: Column(
              mainAxisAlignment: MainAxisAlignment.center,
              children: [
                Icon(icon, color: Colors.white70, size: 24),
                const SizedBox(height: 2),
                Text(tip, style: const TextStyle(color: Colors.white54, fontSize: 10)),
              ],
            ),
          ),
        ),
      );
    }
    return Padding(
      padding: const EdgeInsets.fromLTRB(10, 2, 10, 10),
      child: Column(
        children: [
          const Spacer(),
          Row(children: [
            key(Icons.arrow_back, 'left', '左滑'),
            key(Icons.arrow_upward, 'up', '上滑'),
            key(Icons.arrow_downward, 'down', '下滑'),
            key(Icons.arrow_forward, 'right', '右滑'),
          ]),
          const SizedBox(height: 6),
          Row(children: [
            key(Icons.touch_app, 'forward', '靠近'),
            key(Icons.home_outlined, '', '主页', onTap: () => _page('home')),
            key(Icons.apps, '', '菜单', onTap: () => _page('menu')),
            key(Icons.notifications_none, '', '通知', onTap: () => _page('notify')),
          ]),
          const Spacer(),
          Text(label, style: const TextStyle(color: Colors.white54, fontSize: 12)),
        ],
      ),
    );
  }


}

/// Live view of the glasses camera.
///
/// The device streams JPEG frames over UDP (port 8092) only while this page is open: the camera is the most power
/// hungry peripheral, so it is switched on by the first keepalive and switched off three seconds after the last one.
/// The frames are also the still picture - 拍照 simply writes the current JPEG to the gallery.
/// App-private external directory: writable on every Android version without a storage permission request.
const String _baseDir = '/storage/emulated/0/Android/data/com.tgai.tg_helper_mobile/files/TGHelper';

class GlassesCameraScreen extends StatefulWidget {
  const GlassesCameraScreen({super.key, required this.host});
  final String host;

  @override
  State<GlassesCameraScreen> createState() => _GlassesCameraScreenState();
}

class _GlassesCameraScreenState extends State<GlassesCameraScreen> {
  RawDatagramSocket? _sock;
  Timer? _ping;
  Timer? _repaint;
  Uint8List? _jpg;
  ui.Image? _img;
  int _seq = -1;
  final Map<int, Uint8List> _chunks = {};
  bool _decoding = false;
  int _fps = 0;
  int _n = 0;
  DateTime lastFrame = DateTime.fromMillisecondsSinceEpoch(0);
  late final GlassesHttp _api = GlassesHttp(widget.host);
  String _status = '连接中…';
  double _sat = 1.6;
  double _bright = 0.0;
  double _contrast = 1.0;
  RandomAccessFile? _rec;
  String? _recPath;
  int _recFrames = 0;
  DateTime? _recStart;
  Timer? _recTick;
  Duration _recElapsed = Duration.zero;
  bool _recBlink = true;
  RawDatagramSocket? _audioSock;
  RandomAccessFile? _pcmFile;   // 边收边写，长录像不再把几十 MB PCM 攒在内存里
  int _pcmBytes = 0;
  int _audioExpected = -1;
  String? _pcmPath;
  Timer? _audioPing;

  @override
  void initState() {
    super.initState();
    _start();
    _repaint = Timer.periodic(const Duration(seconds: 1), (_) {
      if (mounted) setState(() => _fps = _n);
      _n = 0;
    });
  }

  Future<void> _start() async {
    try {
      _sock = await RawDatagramSocket.bind(InternetAddress.anyIPv4, 0);
      final target = InternetAddress(widget.host);
      void ping() => _sock?.send(utf8.encode('start'), target, 8092);
      ping();
      _ping = Timer.periodic(const Duration(milliseconds: 500), (_) => ping());
      _sock!.listen(_onData);
      // Ask the glasses to open their camera application: it owns the sensor, and opening the page on the phone is
      // what starts the forwarder (the panel then shows the "已转发给手机" screen instead of the preview).
      _api.get('/ctl?page=camera');
      // Only re-ask when the stream has really stalled: re-opening the glasses camera page resets its viewfinder
      // state, and doing that while a recording is running was what silenced the second recording.
      var lastAsk = DateTime.now();
      Timer.periodic(const Duration(seconds: 4), (_) {
        if (!mounted) return;
        final stalled = DateTime.now().difference(lastFrame) > const Duration(seconds: 8);
        final quiet = DateTime.now().difference(lastAsk) > const Duration(seconds: 10);
        if (stalled && quiet) {
          lastAsk = DateTime.now();
          _api.get('/ctl?page=camera');
        }
      });
      if (mounted) setState(() => _status = '已连接');
    } catch (e) {
      if (mounted) setState(() => _status = '连接失败');
    }
  }

  void _onData(RawSocketEvent e) {
    if (e != RawSocketEvent.read) return;
    final dg = _sock?.receive();
    if (dg == null) return;
    final d = dg.data;
    if (d.length < 5 || d[0] != 0x04) return;
    final seq = d[1];
    if (seq != _seq) {
      _seq = seq;
      _chunks.clear();
    }
    _chunks[d[2]] = Uint8List.fromList(d.sublist(4));
    if (d[3] == 1) {
      // Only a complete frame is worth showing. Assembling whatever chunks happened to arrive is what produced the
      // torn, banded picture: a lost datagram left a slice of an older frame in the middle of the new one.
      final want = d[2] + 1;
      if (_chunks.length == want) {
        final b = BytesBuilder();
        for (var i = 0; i < want; i++) {
          final c = _chunks[i];
          if (c == null) {
            _chunks.clear();
            return;
          }
          b.add(c);
        }
        final jpg = b.takeBytes();
        _chunks.clear();
        lastFrame = DateTime.now();
        _n++;
        _onFrame(jpg);
      } else {
        _chunks.clear();
      }
    }
  }

  Future<void> _onFrame(Uint8List jpg) async {
    _jpg = jpg;
    final rec = _rec;
    if (rec != null) {
      try {
        await rec.writeFrom(jpg);
        _recFrames++;
      } catch (_) {}
    }
    if (_decoding) return;   // never queue frames: a late one is worthless
    _decoding = true;
    try {
      // Decoding at the display size instead of the camera's 800x800 is several times cheaper, which is what kept the
      // preview at 2-4 fps on the phone.
      final codec = await ui.instantiateImageCodec(jpg, targetWidth: 480);
      final frame = await codec.getNextFrame();
      if (mounted) setState(() => _img = frame.image);
    } catch (_) {
      // a dropped frame is fine
    }
    _decoding = false;
  }

  /// Record to an MJPEG file: the JPEG frames are concatenated exactly as they arrive, which players such as VLC
  /// play directly and editors can transcode. No re-encoding, no CPU cost on a phone that is already decoding.
  Future<void> _toggleRecord() async {
    if (_rec != null) {
      final frames = _recFrames;
      final path = _recPath;
      final started = _recStart;
      _stopRecClock();
      await _rec!.close();
      _rec = null;
      await _stopAudio();
      if (mounted) setState(() => _status = '正在转成 MP4（含声音）…');
      final secs = started == null ? 0.0 : DateTime.now().difference(started).inMilliseconds / 1000.0;
      final fps = (secs > 0.3 ? frames / secs : 10).clamp(5, 30).round();
      final vdir = await _mediaDir('videos');
      final out = '${vdir.path}/TG_${DateTime.now().millisecondsSinceEpoch}.mp4';
      try {
        // The host turns the JPEG sequence into H.264 with the phone's hardware encoder, so the file lands in the
        // gallery as a normal video instead of a raw frame dump.
        const ch = MethodChannel('tg.mp4');
        final n = await ch.invokeMethod<int>('convert', {
          'inPath': path,
          'outPath': out,
          'fps': fps,
          'pcmPath': _pcmPath ?? '',
        });
        String extra = '';
        try {
          await ch.invokeMethod<String>('publish', {
            'inPath': out,
            'name': out.split('/').last,
            'kind': 'video',
            'mime': 'video/mp4',
          });
          extra = '，已加入相册';
        } catch (_) {
          extra = '（相册登记失败）';
        }
        if (!mounted) return;
        setState(() => _status = '已保存 ${out.split('/').last}（$n 帧 MP4，$fps fps）$extra');
      } catch (e) {
        if (mounted) setState(() => _status = 'MP4 转换失败（保留 MJPEG）：$e');
      }
      return;
    }
    try {
      final dir = await _mediaDir('videos');
      await dir.create(recursive: true);
      // ignore: avoid_print
      print('record dir: ${dir.path} exists=${await dir.exists()}');
      _recPath = '${dir.path}/TG_${DateTime.now().millisecondsSinceEpoch}.mjpeg';
      _rec = await File(_recPath!).open(mode: FileMode.write);
      _recFrames = 0;
      _recStart = DateTime.now();
      _startRecClock();
      await _startAudio();
      if (mounted) setState(() => _status = '录制中…（含声音）');
    } catch (e) {
      if (mounted) setState(() => _status = '无法录制：$e');
    }
  }

  /// Saturation about the luma weights, contrast around mid grey, brightness as an offset.
  /// Result is a 5x4 colour matrix in the order Flutter expects (row major, offset last in each row).
  List<double> _colorMatrix() {
    const lr = 0.2126, lg = 0.7152, lb = 0.0722;
    final s = _sat, c = _contrast;
    final off = 128.0 * (1 - c) + _bright * 255.0;
    final rr = (lr * (1 - s) + s) * c;
    final rg = (lg * (1 - s)) * c;
    final rb = (lb * (1 - s)) * c;
    final gr = (lr * (1 - s)) * c;
    final gg = (lg * (1 - s) + s) * c;
    final gb = (lb * (1 - s)) * c;
    final br = (lr * (1 - s)) * c;
    final bg = (lg * (1 - s)) * c;
    final bb = (lb * (1 - s) + s) * c;
    return <double>[
      rr, rg, rb, 0, off,
      gr, gg, gb, 0, off,
      br, bg, bb, 0, off,
      0, 0, 0, 1, 0,
    ];
  }

  Widget _slider(String label, double value, double lo, double hi, ValueChanged<double> onChanged) {
    return Row(
      children: [
        SizedBox(width: 54, child: Text(label, style: const TextStyle(color: Colors.white70, fontSize: 12))),
        Expanded(
          child: Slider(
            value: value,
            min: lo,
            max: hi,
            onChanged: onChanged,
          ),
        ),
      ],
    );
  }

  /// A directory this app may write to. Hard-coding /storage/emulated/0/Android/data/<pkg>/... fails with OS error 13
  /// on modern Android; path_provider returns the same place through the platform, which is always writable.
  Future<Directory> _mediaDir(String kind) async {
    Directory? base;
    try {
      base = await getExternalStorageDirectory();
    } catch (_) {}
    base ??= await getApplicationDocumentsDirectory();
    final dir = Directory('${base.path}/TGHelper/$kind');
    await dir.create(recursive: true);
    return dir;
  }

  /// Subscribe to the glasses microphone while recording. The device streams PCM16 mono at 16 kHz only while this
  /// socket keeps asking, so the microphone costs nothing when nobody records.
  Future<void> _startAudio() async {
    try {
      final dir = await _mediaDir('videos');
      _pcmPath = '${dir.path}/TG_${DateTime.now().millisecondsSinceEpoch}.pcm';
      _pcmBytes = 0;
      await _pcmFile?.close();
      _pcmFile = await File(_pcmPath!).open(mode: FileMode.write);
      _audioExpected = -1;
      final sock = await RawDatagramSocket.bind(InternetAddress.anyIPv4, 0);
      _audioSock = sock;
      final target = InternetAddress(widget.host);
      _audioPing = Timer.periodic(const Duration(milliseconds: 200), (_) {
        sock.send(utf8.encode('start'), target, 8093);
      });
      sock.listen((event) {
        if (event != RawSocketEvent.read) return;
        final dg = sock.receive();
        if (dg == null) return;
        final d = dg.data;
        // [0x06][seq][current block][previous block]: the spare copy rebuilds a single lost datagram, and an
        // unrecoverable gap is filled with silence so the sound keeps its place instead of jumping.
        if (d.length > 2 && d[0] == 0x06) {
          final seq = d[1];
          final blockLen = (d.length - 2) ~/ 2;
          final cur = Uint8List.sublistView(d, 2, 2 + blockLen);
          final prev = blockLen > 0 && d.length >= 2 + blockLen * 2
              ? Uint8List.sublistView(d, 2 + blockLen, 2 + blockLen * 2)
              : null;
          if (_audioExpected < 0) {
            _pcmFile?.writeFromSync(cur);
            _pcmBytes += cur.length;
            _audioExpected = (seq + 1) & 0xFF;
          } else {
            final delta = (seq - _audioExpected) & 0xFF;
            if (delta == 0) {
              _pcmFile?.writeFromSync(cur);
              _pcmBytes += cur.length;
              _audioExpected = (seq + 1) & 0xFF;
            } else if (delta == 1 && prev != null) {
              _pcmFile?.writeFromSync(prev);
              _pcmFile?.writeFromSync(cur);
              _pcmBytes += prev.length + cur.length;
              _audioExpected = (seq + 1) & 0xFF;
            } else if (delta < 64) {
              if (prev != null) {
                _pcmFile?.writeFromSync(Uint8List(prev.length * (delta - 1)));
                _pcmBytes += prev.length * (delta - 1);
                _pcmFile?.writeFromSync(prev);
                _pcmBytes += prev.length;
              } else {
                _pcmFile?.writeFromSync(Uint8List(blockLen * delta));
                _pcmBytes += blockLen * delta;
              }
              _pcmFile?.writeFromSync(cur);
              _pcmBytes += cur.length;
              _audioExpected = (seq + 1) & 0xFF;
            }
          }
        } else if (d.length > 2 && d[0] == 0x05) {
          _pcmFile?.writeFromSync(Uint8List.sublistView(d, 2));
          _pcmBytes += d.length - 2;
        }
      });
    } catch (_) {
      // recording still works without sound
    }
  }

  Future<void> _stopAudio() async {
    _audioPing?.cancel();
    _audioPing = null;
    _audioSock?.close();
    _audioSock = null;
    try {
      await _pcmFile?.flush();
      await _pcmFile?.close();
    } catch (_) {}
    _pcmFile = null;
    try {
      final path = _pcmPath;
      if (path != null && _pcmBytes <= 0) {
        final f = File(path);
        if (await f.exists()) await f.delete();
      }
    } catch (_) {}
    _pcmBytes = 0;
  }

  String _fmtElapsed(Duration d) {
    final m = d.inMinutes.remainder(60).toString().padLeft(2, '0');
    final sec = d.inSeconds.remainder(60).toString().padLeft(2, '0');
    return '$m:$sec';
  }

  /// Ticks twice a second: the red dot blinks and the counter advances while a recording is running.
  void _startRecClock() {
    _recElapsed = Duration.zero;
    _recBlink = true;
    _recTick?.cancel();
    _recTick = Timer.periodic(const Duration(milliseconds: 500), (_) {
      if (!mounted) return;
      setState(() {
        _recElapsed += const Duration(milliseconds: 500);
        _recBlink = !_recBlink;
      });
    });
  }

  void _stopRecClock() {
    _recTick?.cancel();
    _recTick = null;
    _recBlink = false;
  }

  Future<void> _snap() async {
    final jpg = _jpg;
    if (jpg == null) {
      if (mounted) setState(() => _status = '还没有画面');
      return;
    }
    try {
      final dir = await _mediaDir('photos');
      await dir.create(recursive: true);
      final name = 'TG_${DateTime.now().millisecondsSinceEpoch}.jpg';
      final f = File('${dir.path}/$name');
      await f.writeAsBytes(jpg);
      String extra = '';
      try {
        const ch = MethodChannel('tg.mp4');
        await ch.invokeMethod<String>('publish', {'inPath': f.path, 'name': name, 'kind': 'image', 'mime': 'image/jpeg'});
        extra = '，已加入相册';
      } catch (_) {
        extra = '（相册登记失败）';
      }
      if (mounted) setState(() => _status = '已保存 $name$extra');
    } catch (e) {
      if (mounted) setState(() => _status = '保存失败：$e');
    }
  }

  @override
  void dispose() {
    _ping?.cancel();
    _repaint?.cancel();
    _sock?.close();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      backgroundColor: Colors.black,
      appBar: AppBar(
        backgroundColor: Colors.black,
        foregroundColor: Colors.white,
        title: const Text('眼镜相机'),
        actions: [
          if (_rec != null)
            Center(
              child: Padding(
                padding: const EdgeInsets.only(right: 10),
                child: Row(
                  mainAxisSize: MainAxisSize.min,
                  children: [
                    AnimatedOpacity(
                      opacity: _recBlink ? 1.0 : 0.15,
                      duration: const Duration(milliseconds: 200),
                      child: const Icon(Icons.fiber_manual_record, color: Colors.redAccent, size: 14),
                    ),
                    const SizedBox(width: 4),
                    Text(_fmtElapsed(_recElapsed), style: const TextStyle(fontSize: 13, color: Colors.white)),
                  ],
                ),
              ),
            ),
          Center(
            child: Padding(
              padding: const EdgeInsets.only(right: 12),
              child: Text('$_fps fps', style: const TextStyle(fontSize: 12, color: Colors.white54)),
            ),
          ),
        ],
      ),
      body: Column(
        children: [
          Expanded(
            child: Center(
              child: _img == null
                  ? Text(_status, style: const TextStyle(color: Colors.grey))
                  // The sensor is mounted a quarter turn: the camera application rotates it for the panel, so the
                  // phone view needs the same turn to look upright.
                  : ColorFiltered(
                      colorFilter: ColorFilter.matrix(_colorMatrix()),
                      child: RotatedBox(
                        quarterTurns: 1,
                        child: SizedBox.expand(child: RawImage(image: _img, fit: BoxFit.contain)),
                      ),
                    ),
            ),
          ),
          // Picture console: the sensor stream is fairly flat, so the wearer can lift saturation, brightness and
          // contrast here instead of accepting a washed out picture.
          ColorFiltered(
            colorFilter: ColorFilter.matrix(_colorMatrix()),
            child: const SizedBox(height: 0),
          ),
          Padding(
            padding: const EdgeInsets.fromLTRB(14, 2, 14, 4),
            child: Column(
              children: [
                _slider('饱和度', _sat, 0.5, 3.0, (v) => setState(() => _sat = v)),
                _slider('亮度', _bright, -0.4, 0.4, (v) => setState(() => _bright = v)),
                _slider('对比度', _contrast, 0.6, 2.0, (v) => setState(() => _contrast = v)),
              ],
            ),
          ),
          Padding(
            padding: const EdgeInsets.fromLTRB(16, 0, 16, 12),
            child: Row(
              children: [
                Expanded(
                  child: SizedBox(
                    height: 52,
                    child: FilledButton.icon(
                      onPressed: _snap,
                      icon: const Icon(Icons.camera_alt),
                      label: const Text('拍照'),
                    ),
                  ),
                ),
                const SizedBox(width: 10),
                Expanded(
                  child: SizedBox(
                    height: 52,
                    child: FilledButton.icon(
                      style: FilledButton.styleFrom(
                        backgroundColor: _rec == null ? const Color(0xFF9F1239) : const Color(0xFFB91C1C),
                      ),
                      onPressed: _toggleRecord,
                      icon: Icon(_rec == null ? Icons.videocam : Icons.stop),
                      label: Text(_rec == null ? '录像' : '停止'),
                    ),
                  ),
                ),
              ],
            ),
          ),
          Padding(
            padding: const EdgeInsets.only(bottom: 10),
            child: Text(_status, style: const TextStyle(color: Colors.white38, fontSize: 12)),
          ),
        ],
      ),
    );
  }
}
