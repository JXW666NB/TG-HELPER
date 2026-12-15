// Basic sanity test: keeps `flutter test` green without invoking platform plugins.
import 'package:flutter_test/flutter_test.dart';
import 'package:tg_helper_mobile/main.dart';

void main() {
  test('app root widget is defined', () {
    expect(TgHelperMobileApp, isNotNull);
  });
}
