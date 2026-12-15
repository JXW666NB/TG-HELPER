import 'dart:async';
import 'dart:convert';
import 'dart:io';

/// LAN discovery shared by the phone: announce this phone so the computer can show it as online, and find the
/// computer (and the glasses) by broadcast instead of asking the wearer for an address.
///
/// The protocol is the one in TGOS_APP_DESIGN.md chapter 27: probe with TGH-DISCOVER / TGOS-DISCOVER and answer
/// probes with a small JSON describing the sender.
class LanDiscovery {
  LanDiscovery._();

  static final LanDiscovery instance = LanDiscovery._();

  static const int port = 9999;
  static const String magic = 'TGH-DISCOVER';
  static const String glassesMagic = 'TGOS-DISCOVER';

  Timer? _announce;
  String pcApiBase = '';
  String glassesHost = '';

  String get _phoneName {
    final host = Platform.localHostname;
    return host.isEmpty ? 'TGH-PHONE' : host;
  }

  /// Announces this phone every ten seconds; the computer expires entries that stay silent for ninety.
  void startAnnouncing() {
    _announce ??= Timer.periodic(const Duration(seconds: 10), (_) => _sendAnnounce());
    _sendAnnounce();
  }

  void stopAnnouncing() {
    _announce?.cancel();
    _announce = null;
  }

  Future<void> _sendAnnounce() async {
    RawDatagramSocket? sock;
    try {
      sock = await RawDatagramSocket.bind(InternetAddress.anyIPv4, 0);
      sock.broadcastEnabled = true;
      final payload = jsonEncode({
        'tgh': 1,
        'kind': 'phone',
        'name': _phoneName,
        'port': 0,
      });
      sock.send(utf8.encode(payload), InternetAddress('255.255.255.255'), port);
    } catch (_) {
      // A broadcast failing is normal on some networks; the next tick tries again.
    } finally {
      sock?.close();
    }
  }

  /// Asks the LAN who is there. Returns the first answer of the requested kind.
  Future<Map<String, dynamic>?> probe({String kind = 'pc', int rounds = 3}) async {
    RawDatagramSocket? sock;
    try {
      sock = await RawDatagramSocket.bind(InternetAddress.anyIPv4, 0);
      sock.broadcastEnabled = true;
      final completer = Completer<Map<String, dynamic>?>();
      sock.listen((event) {
        if (event != RawSocketEvent.read) return;
        final dg = sock!.receive();
        if (dg == null) return;
        try {
          final j = jsonDecode(utf8.decode(dg.data, allowMalformed: true));
          if (j is Map && (j['kind'] ?? '') == kind && !completer.isCompleted) {
            completer.complete(Map<String, dynamic>.from(j));
          }
        } catch (_) {}
      });
      final magicToSend = kind == 'glasses' ? glassesMagic : magic;
      for (var i = 0; i < rounds; i++) {
        sock.send(utf8.encode(magicToSend), InternetAddress('255.255.255.255'), port);
        final got = await completer.future
            .timeout(const Duration(milliseconds: 1500), onTimeout: () => null);
        if (got != null) {
          if (kind == 'pc') {
            final api = (got['api'] ?? '').toString();
            if (api.isNotEmpty) pcApiBase = api;
          }
          return got;
        }
      }
      return null;
    } catch (_) {
      return null;
    } finally {
      sock?.close();
    }
  }
}
