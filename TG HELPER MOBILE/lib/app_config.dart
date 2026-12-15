import 'package:shared_preferences/shared_preferences.dart';

/// 应用配置（与电脑版字段对齐：ai_api_key / ai_base_url / ai_model / multimodal_* / personality）
class AppConfig {
  static final AppConfig instance = AppConfig._();

  AppConfig._();

  // ===== AI 主模型配置 =====
  String apiKey = '';
  String baseUrl = 'https://api.moonshot.cn/v1';
  String model = 'kimi-k2.5';
  double temperature = 1.0;
  int maxTokens = 8000;

  // ===== 多模态（图片分析）配置 =====
  bool multimodalEnabled = false;
  String multimodalApiKey = '';
  String multimodalBaseUrl = '';
  String multimodalModel = '';

  // ===== 深度思考 =====
  bool thinkingEnabled = false;
  String reasoningEffort = 'high';

  // ===== 人格 =====
  String personality = 'TGAI';

  // ===== 电脑协作 =====
  String pcBridgeUrl = '';
  String pcBridgeToken = '';
  bool pcAutoConfirm = true;
  String pcPersona = 'TGAI';

  // ===== 记忆同步 =====
  bool memorySyncEnabled = false;

  // ===== 无障碍引导标记 =====
  bool onboardingDone = false;

  bool get isConfigured => apiKey.isNotEmpty;

  Future<void> load() async {
    final prefs = await SharedPreferences.getInstance();
    apiKey = prefs.getString('ai_api_key') ?? '';
    baseUrl = prefs.getString('ai_base_url') ?? 'https://api.moonshot.cn/v1';
    model = prefs.getString('ai_model') ?? 'kimi-k2.5';
    temperature = prefs.getDouble('temperature') ?? 1.0;
    maxTokens = prefs.getInt('max_tokens') ?? 8000;
    multimodalEnabled = prefs.getBool('multimodal_enabled') ?? false;
    multimodalApiKey = prefs.getString('multimodal_api_key') ?? '';
    multimodalBaseUrl = prefs.getString('multimodal_base_url') ?? '';
    multimodalModel = prefs.getString('multimodal_model') ?? '';
    thinkingEnabled = prefs.getBool('thinking_enabled') ?? false;
    reasoningEffort = prefs.getString('reasoning_effort') ?? 'high';
    personality = prefs.getString('personality') ?? 'TGAI';
    pcBridgeUrl = prefs.getString('pc_bridge_url') ?? '';
    pcBridgeToken = prefs.getString('pc_bridge_token') ?? '';
    pcAutoConfirm = prefs.getBool('pc_auto_confirm') ?? true;
    pcPersona = prefs.getString('pc_persona') ?? 'TGAI';
    memorySyncEnabled = prefs.getBool('memory_sync_enabled') ?? false;
    onboardingDone = prefs.getBool('onboarding_done') ?? false;
  }

  Future<void> save() async {
    final prefs = await SharedPreferences.getInstance();
    await prefs.setString('ai_api_key', apiKey);
    await prefs.setString('ai_base_url', baseUrl);
    await prefs.setString('ai_model', model);
    await prefs.setDouble('temperature', temperature);
    await prefs.setInt('max_tokens', maxTokens);
    await prefs.setBool('multimodal_enabled', multimodalEnabled);
    await prefs.setString('multimodal_api_key', multimodalApiKey);
    await prefs.setString('multimodal_base_url', multimodalBaseUrl);
    await prefs.setString('multimodal_model', multimodalModel);
    await prefs.setBool('thinking_enabled', thinkingEnabled);
    await prefs.setString('reasoning_effort', reasoningEffort);
    await prefs.setString('personality', personality);
    await prefs.setString('pc_bridge_url', pcBridgeUrl);
    await prefs.setString('pc_bridge_token', pcBridgeToken);
    await prefs.setBool('pc_auto_confirm', pcAutoConfirm);
    await prefs.setString('pc_persona', pcPersona);
    await prefs.setBool('memory_sync_enabled', memorySyncEnabled);
    await prefs.setBool('onboarding_done', onboardingDone);
  }

  /// 当前人格对应的记忆会话标识（与电脑版记忆按人格隔离保持一致）
  String get memoryPersona => personality.isEmpty ? 'TGAI' : personality;
}