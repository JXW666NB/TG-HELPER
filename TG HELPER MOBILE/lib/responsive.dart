import 'package:flutter/material.dart';

/// 响应式布局参数：根据屏幕宽度区分 手机 / 平板竖屏 / 平板横屏
/// 参考 Android 惯例：宽度 >= 600dp 视为平板；横屏时宽度 > 高度
class Responsive {
  /// 是否为平板（宽度 >= 600dp）
  static bool isTablet(BuildContext context) =>
      MediaQuery.of(context).size.width >= 600;

  /// 是否横屏
  static bool isLandscape(BuildContext context) =>
      MediaQuery.of(context).size.width >= MediaQuery.of(context).size.height;

  /// 内容最大宽度（聊天 / 设置居中区）
  static double maxContentWidth(BuildContext context) {
    final w = MediaQuery.of(context).size.width;
    if (w >= 1200) return 1200; // 大屏平板横屏
    if (w >= 840) return 1100; // 平板横屏
    if (w >= 600) return 1000; // 平板竖屏
    return 760; // 手机
  }

  /// AI 消息气泡最大宽度
  static double maxBubbleWidth(BuildContext context) {
    final w = MediaQuery.of(context).size.width;
    if (w >= 1200) return 900;
    if (w >= 840) return 780;
    if (w >= 600) return 700;
    return MediaQuery.of(context).size.width * 0.82;
  }

  /// 输入栏水平留白（平板更大，避免输入框过窄）
  static double inputPadding(BuildContext context) {
    if (MediaQuery.of(context).size.width >= 840) return 24;
    return 12;
  }

  /// 消息列表水平留白
  static double listPadding(BuildContext context) {
    if (MediaQuery.of(context).size.width >= 840) return 20;
    return 16;
  }
}