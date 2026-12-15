import 'dart:async';
import 'dart:io';

import 'package:flutter/material.dart';
import 'package:flutter_markdown/flutter_markdown.dart';

import '../app_config.dart';
import '../models/chat_message.dart';
import '../responsive.dart';
import '../services/agent_engine.dart';
import '../services/memory_store.dart';
import '../services/native_bridge.dart';
import '../services/pc_bridge.dart';
import '../tools/mobile_tools.dart';

/// 聊天主界面（极简黑白风格，参考 TGAI 网页聊天界面）
class ChatScreen extends StatefulWidget {
  const ChatScreen({super.key});

  @override
  State<ChatScreen> createState() => _ChatScreenState();
}

class _ChatScreenState extends State<ChatScreen> {
  final List<ChatMessage> _messages = [];
  final TextEditingController _inputController = TextEditingController();
  final ScrollController _scrollController = ScrollController();

  late AgentEngine _engine;
  bool _accessibilityEnabled = false;
  bool _loading = false;
  bool _listening = false;
  bool _capsuleVisible = false;
  StreamSubscription<Map<String, dynamic>>? _pcTaskSub;

  @override
  void initState() {
    super.initState();
    _engine = AgentEngine(tools: buildMobileToolRegistry(), callbacks: AgentCallbacks());
    _loadHistory();
    _engine.callbacks.onThinking = (t) {
      if (!mounted || t.isEmpty) return;
      setState(() {
        final last = _messages.isNotEmpty ? _messages.last : null;
        // 流式累积/修正（含碎片覆盖）：新思考以旧为前缀，或旧包含新（旧带碎片）→ 更新
        if (last != null &&
            last.role == 'assistant' &&
            (last.thinking == null ||
                t.startsWith(last.thinking ?? '') ||
                (last.thinking?.contains(t) ?? false))) {
          _messages[_messages.length - 1] = last.copyWith(thinking: t);
        } else {
          _messages.add(ChatMessage(
              role: 'assistant',
              content: '',
              thinking: t,
              timestamp: DateTime.now()));
        }
      });
      _scrollToBottom();
    };
    _engine.callbacks.onMessage = (m) {
      if (!mounted || m.isEmpty) return;
      setState(() {
        final last = _messages.isNotEmpty ? _messages.last : null;
        // 流式输出是累积文本：若新文本以旧文本为前缀（增长中）则更新；
        // 若旧文本包含新文本（旧文本带 JSON 碎片被闭合内容修正）也更新，避免重复气泡；
        // 否则视为新一轮 AI 回复（工具调用后再次输出）新增一条
        if (last != null &&
            last.role == 'assistant' &&
            (last.content.isEmpty ||
                m.startsWith(last.content) ||
                last.content.contains(m))) {
          _messages[_messages.length - 1] = last.copyWith(content: m);
        } else {
          _messages.add(ChatMessage(
              role: 'assistant', content: m, timestamp: DateTime.now()));
        }
      });
      // 流式同步到悬浮窗：胶囊直接显示 AI 回复内容（实时可见）+ 聊天面板消息
      if (_capsuleVisible) {
        NativeBridge.updateTaskStatus(m);
        NativeBridge.bubbleAddMessage('assistant', m);
      }
      _scrollToBottom();
    };
    _engine.callbacks.onToolResult = (tool, result) {
      if (!mounted || result.isEmpty) return;
      setState(() {
        _messages.add(ChatMessage(
            role: 'system', content: '使用 $tool', timestamp: DateTime.now()));
      });
      _scrollToBottom();
    };
    _engine.callbacks.onStatus = (status) {
      // 仅当已进入悬浮窗模式（AI 正在操作手机）时更新胶囊文字；
      // 纯聊天/信息类任务不主动显示胶囊、不启动前台服务、不退后台
      if (_capsuleVisible) {
        NativeBridge.updateTaskStatus(status);
      }
    };
    // AI 首次执行"操作手机界面"类工具时进入悬浮窗模式（显示胶囊 + 前台服务保活）
    // 引擎会等待此回调完成后再执行工具，确保退后台前保活已就绪
    _engine.callbacks.onUiAction = (tool) async {
      // 打开应用的场景：目标 App 前台化后本 App 自然后台，无需（也不应）先退后台，
      // 否则会触发 Android 后台启动限制/国产 ROM「是否打开 XX」确认框
      final isOpenApp = tool == 'ui_open_app';
      await _enterOverlayMode(skipMinimize: isOpenApp);
    };
    _engine.callbacks.onFinish = (_) {
      if (!mounted) return;
      setState(() => _loading = false);
      _finishCapsule();
    };
    _engine.callbacks.onError = (e) {
      if (!mounted) return;
      setState(() {
        _loading = false;
        _messages.add(ChatMessage(
            role: 'system', content: e, timestamp: DateTime.now()));
      });
      _finishCapsule();
      _scrollToBottom();
    };

    // 悬浮窗聊天面板发来的消息 → 走同一套发送流程
    NativeBridge.onBubbleSend = (text) {
      if (!mounted) return;
      if (_loading) {
        _toast('AI 正在执行任务，请稍候再发');
        return;
      }
      _sendText(text);
    };

    // 持久订阅电脑任务完成事件：前台聊天界面始终显示（不依赖 AI 会话是否活跃）
    _pcTaskSub = PcBridge.instance.taskEvents.listen((ev) {
      if (!mounted) return;
      final done = ev['status'] == 'done';
      final body = done
          ? ((ev['final']?.toString().isNotEmpty ?? false)
              ? ev['final'].toString()
              : '电脑已完成任务')
          : '电脑任务失败：${ev['error'] ?? '未知错误'}';
      final text = '${done ? '电脑任务完成' : '电脑任务失败'}：$body';
      setState(() {
        _messages.add(ChatMessage(
            role: 'assistant', content: text, timestamp: DateTime.now()));
      });
      // 悬浮窗聊天面板同步显示
      if (_capsuleVisible) {
        NativeBridge.bubbleAddMessage('assistant', text);
      }
      _scrollToBottom();
    });

    _init();
  }

  Future<void> _init() async {
    final enabled = await NativeBridge.getAccessibilityStatus();
    final history = await MemoryStore.instance
        .getRecentMessages(AppConfig.instance.memoryPersona, 50);
    await _engine.loadPersonaPrompt(AppConfig.instance.personality);
    if (!mounted) return;
    setState(() {
      _accessibilityEnabled = enabled;
      // 只显示正常对话（user/assistant）；system 工具调用记录仅供 AI 上下文，不在界面展示
      _messages.addAll(history
          .where((m) => m['role'] != 'system')
          .map((m) => ChatMessage(
                role: m['role'] as String,
                content: m['content'] as String? ?? '',
                timestamp:
                    DateTime.tryParse(m['ts'] as String? ?? '') ?? DateTime.now(),
                imagePath: m['image_path'] as String?,
              )));
    });
    _scrollToBottom();
  }

  void _scrollToBottom() {
    WidgetsBinding.instance.addPostFrameCallback((_) {
      if (_scrollController.hasClients) {
        _scrollController.animateTo(
          _scrollController.position.maxScrollExtent,
          duration: const Duration(milliseconds: 200),
          curve: Curves.easeOut,
        );
      }
    });
  }

  /// 悬浮胶囊：执行状态显示（App 切后台也能看到）
  Future<void> _hideStatusCapsule() async {
    if (_capsuleVisible) {
      await NativeBridge.hideTaskStatus();
      _capsuleVisible = false;
    }
  }

  /// 任务完成：胶囊短暂显示「任务完成」后消失
  Future<void> _finishCapsule() async {
    if (!_capsuleVisible) return;
    await NativeBridge.updateTaskStatus('任务完成');
    await Future.delayed(const Duration(milliseconds: 1200));
    await _hideStatusCapsule();
  }

  /// 进入悬浮窗模式：显示胶囊（无障碍浮窗，无需悬浮窗权限）→ 退到桌面（让用户看到 AI 操作手机）
  /// [skipMinimize]：打开其他 App 等场景不主动退后台（目标 App 前台化后本 App 自然后台）
  Future<void> _enterOverlayMode({bool skipMinimize = false}) async {
    // 胶囊为无障碍浮窗（TYPE_ACCESSIBILITY_OVERLAY），不再需要「显示在其他应用上层」权限
    var shown = _capsuleVisible;
    if (!shown) {
      final r = await NativeBridge.showTaskStatus('AI 正在执行任务');
      if (r.startsWith('SUCCESS')) {
        // 胶囊已显示（无障碍浮窗）
        shown = true;
        _capsuleVisible = true;
      } else if (r.startsWith('WARN')) {
        // 胶囊未显示：通常是无障碍服务未开启 → 无法执行操作类任务
        _toast('无障碍服务未开启，AI 无法操作手机。请先在系统设置-无障碍中开启 TG HELPER');
        return;
      } else {
        _toast('悬浮胶囊未显示: $r');
      }
    }
    // 胶囊确认显示后再退到桌面，避免"退回桌面却没有胶囊"
    if (shown && !skipMinimize) {
      // 同步当前对话到悬浮窗聊天面板
      await NativeBridge.bubbleClear();
      for (final m in _messages) {
        if (m.role == 'user' || m.role == 'assistant') {
          if (m.content.isNotEmpty) {
            await NativeBridge.bubbleAddMessage(m.role, m.content);
          }
        }
      }
      await Future.delayed(const Duration(milliseconds: 400));
      await NativeBridge.minimizeApp();
    }
  }

  /// 从记忆恢复最近对话（Activity 被系统回收重建后，AI 后台任务的回复不丢）
  Future<void> _loadHistory() async {
    try {
      final rows = await MemoryStore.instance
          .getRecentMessages(AppConfig.instance.memoryPersona, 100);
      if (!mounted) return;
      setState(() {
        _messages.clear();
        for (final r in rows) {
          final role = r['role']?.toString() ?? '';
          if (role == 'user' || role == 'assistant') {
            _messages.add(ChatMessage.fromJson(r));
          }
        }
      });
      _scrollToBottom();
    } catch (e) {
      // 恢复失败不影响正常使用
    }
  }

  void _toast(String msg) {
    if (!mounted) return;
    ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text(msg)));
  }

  /// 清空当前对话（清屏）
  Future<void> _clearScreen() async {
    final ok = await showDialog<bool>(
      context: context,
      builder: (context) => AlertDialog(
        backgroundColor: Colors.white,
        title: const Text('清空对话',
            style: TextStyle(fontSize: 16, fontWeight: FontWeight.w700)),
        content: const Text('确定要清空当前对话吗？对话记录将被删除。',
            style: TextStyle(fontSize: 13, color: Color(0xFF555555))),
        actions: [
          TextButton(
            onPressed: () => Navigator.pop(context, false),
            child: const Text('取消', style: TextStyle(color: Color(0xFF888888))),
          ),
          TextButton(
            onPressed: () => Navigator.pop(context, true),
            child: const Text('清空', style: TextStyle(color: Color(0xFFE94560))),
          ),
        ],
      ),
    );
    if (ok != true) return;
    await MemoryStore.instance
        .clearConversation(AppConfig.instance.memoryPersona);
    if (!mounted) return;
    setState(() => _messages.clear());
    if (_capsuleVisible) NativeBridge.bubbleClear();
    _toast('已清空当前对话');
  }

  Future<void> _send() async {
    final text = _inputController.text.trim();
    if (text.isEmpty || _loading) return;
    _inputController.clear();
    await _sendText(text);
  }

  /// 实际发送流程（聊天输入框 / 悬浮窗面板共用）
  Future<void> _sendText(String text) async {
    if (text.trim().isEmpty || _loading) return;

    if (!AppConfig.instance.isConfigured) {
      setState(() {
        _messages.add(ChatMessage(
            role: 'system',
            content: '尚未配置 AI 服务，请前往「设置」填写 API Key',
            timestamp: DateTime.now()));
      });
      return;
    }

    setState(() {
      _loading = true;
      _messages.add(ChatMessage(
          role: 'user', content: text, timestamp: DateTime.now()));
    });
    // 用户消息同步到悬浮窗聊天面板
    if (_capsuleVisible) NativeBridge.bubbleAddMessage('user', text);
    _scrollToBottom();

    // 每次发送前刷新人格（用户可能切换了人格）
    await _engine.loadPersonaPrompt(AppConfig.instance.personality);
    await _engine.run(text);
    if (mounted) setState(() => _loading = false);
  }

  Future<void> _voiceInput() async {
    if (_listening) return;
    setState(() => _listening = true);
    final result = await NativeBridge.startListening();
    setState(() => _listening = false);
    if (result.startsWith('SUCCESS')) {
      final text = result.substring('SUCCESS: '.length).trim();
      if (text.isNotEmpty) {
        _inputController.text = text;
      }
    } else {
      if (!mounted) return;
      ScaffoldMessenger.of(context)
          .showSnackBar(SnackBar(content: Text(result)));
    }
  }

  Future<void> _enableAccessibility() async {
    await NativeBridge.openAccessibilitySettings();
  }

  void _refreshAccessibilityStatus() async {
    final enabled = await NativeBridge.getAccessibilityStatus();
    if (mounted) setState(() => _accessibilityEnabled = enabled);
  }

  @override
  void dispose() {
    _pcTaskSub?.cancel();
    NativeBridge.onBubbleSend = null;
    _inputController.dispose();
    _scrollController.dispose();
    _hideStatusCapsule();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(
        titleSpacing: 16,
        title: Row(
          mainAxisSize: MainAxisSize.min,
          children: [
            Container(
              width: 22,
              height: 22,
              decoration: BoxDecoration(
                color: const Color(0xFF1A1A1A),
                borderRadius: BorderRadius.circular(5),
              ),
              child: const Icon(Icons.smart_toy, size: 14, color: Colors.white),
            ),
            const SizedBox(width: 8),
            Text('TG HELPER · ${AppConfig.instance.personality}',
                style: const TextStyle(
                    fontSize: 16,
                    fontWeight: FontWeight.w700,
                    letterSpacing: -0.3)),
          ],
        ),
        actions: [
          IconButton(
            tooltip: '清屏',
            icon: const Icon(Icons.delete_sweep_outlined,
                size: 20, color: Color(0xFF888888)),
            onPressed: _clearScreen,
          ),
          IconButton(
            tooltip: '无障碍状态',
            icon: Icon(
              _accessibilityEnabled ? Icons.visibility : Icons.visibility_off,
              color: _accessibilityEnabled
                  ? const Color(0xFF2E7D32)
                  : const Color(0xFFF57C00),
              size: 20,
            ),
            onPressed: _refreshAccessibilityStatus,
          ),
        ],
      ),
      body: Center(
        child: ConstrainedBox(
          constraints: BoxConstraints(maxWidth: Responsive.maxContentWidth(context)),
          child: Column(
            children: [
              if (!_accessibilityEnabled)
                Container(
                  width: double.infinity,
                  color: const Color(0xFFFFF8E1),
                  padding:
                      const EdgeInsets.symmetric(horizontal: 16, vertical: 6),
                  child: Row(
                    children: [
                      const Icon(Icons.info_outline,
                          color: Color(0xFFF57C00), size: 16),
                      const SizedBox(width: 6),
                      const Expanded(
                        child: Text(
                          '未开启无障碍服务，AI 将无法操作手机',
                          style: TextStyle(fontSize: 12, color: Color(0xFF795548)),
                        ),
                      ),
                      GestureDetector(
                        onTap: _enableAccessibility,
                        child: const Text('去开启',
                            style: TextStyle(
                                fontSize: 12,
                                color: Color(0xFF1A1A1A),
                                fontWeight: FontWeight.w600)),
                      ),
                    ],
                  ),
                ),
              Expanded(
                child: _messages.isEmpty
                    ? const _EmptyChat()
                    : ListView.builder(
                        controller: _scrollController,
                        padding: EdgeInsets.all(Responsive.listPadding(context)),
                        itemCount: _messages.length + (_loading ? 1 : 0),
                        itemBuilder: (context, index) {
                          if (index >= _messages.length) {
                            // 流式输出中已有内容时不显示打字指示器
                            final last =
                                _messages.isNotEmpty ? _messages.last : null;
                            final showTyping = _loading &&
                                (last == null ||
                                    last.role != 'assistant' ||
                                    (last.content.isEmpty &&
                                        last.thinking == null));
                            return showTyping
                                ? const _TypingIndicator()
                                : const SizedBox.shrink();
                          }
                          return _MessageBubble(message: _messages[index]);
                        },
                      ),
              ),
              _buildInputBar(),
              const SizedBox(height: 8),
            ],
          ),
        ),
      ),
    );
  }

  Widget _buildInputBar() {
    return SafeArea(
      top: false,
      child: Padding(
        padding: EdgeInsets.fromLTRB(
            Responsive.inputPadding(context), 8, Responsive.inputPadding(context), 8),
        child: Row(
          children: [
            IconButton(
              icon: Icon(_listening ? Icons.graphic_eq : Icons.mic_none),
              color: _listening ? const Color(0xFFE94560) : const Color(0xFF888888),
              onPressed: _voiceInput,
            ),
            Expanded(
              child: TextField(
                controller: _inputController,
                minLines: 1,
                maxLines: 4,
                decoration: const InputDecoration(
                  hintText: '输入消息...',
                  hintStyle: TextStyle(color: Color(0xFFBBBBBB)),
                ),
                textInputAction: TextInputAction.send,
                onSubmitted: (_) => _send(),
              ),
            ),
            const SizedBox(width: 8),
            _loading
                ? IconButton(
                    icon: const Icon(Icons.stop, color: Color(0xFFE94560)),
                    onPressed: () => _engine.stop(),
                  )
                : GestureDetector(
                    onTap: _send,
                    child: Container(
                      width: 38,
                      height: 38,
                      decoration: BoxDecoration(
                        color: const Color(0xFF1A1A1A),
                        borderRadius: BorderRadius.circular(8),
                      ),
                      child: const Icon(Icons.arrow_upward,
                          color: Colors.white, size: 18),
                    ),
                  ),
          ],
        ),
      ),
    );
  }
}

/// 空状态（参考 TGAI 网页欢迎页）
class _EmptyChat extends StatelessWidget {
  const _EmptyChat();

  @override
  Widget build(BuildContext context) {
    return Center(
      child: Column(
        mainAxisAlignment: MainAxisAlignment.center,
        children: [
          Container(
            width: 56,
            height: 56,
            decoration: BoxDecoration(
              color: const Color(0xFFF5F5F5),
              borderRadius: BorderRadius.circular(12),
            ),
            child: const Icon(Icons.smart_toy,
                size: 30, color: Color(0xFF1A1A1A)),
          ),
          const SizedBox(height: 20),
          const Text(
            'TG HELPER',
            style: TextStyle(
              fontSize: 24,
              fontWeight: FontWeight.w800,
              letterSpacing: 1,
            ),
          ),
          const SizedBox(height: 8),
          const Text(
            '你的全能 AI 私人助手',
            style: TextStyle(fontSize: 14, color: Color(0xFF888888)),
          ),
          const SizedBox(height: 28),
          const Text(
            '试试对我说',
            style: TextStyle(fontSize: 12, color: Color(0xFFAAAAAA)),
          ),
          const SizedBox(height: 6),
          const Text(
            '打开微信\n看看当前屏幕有什么\n用摄像头拍张照\n把灯打开\n让电脑整理桌面文件',
            textAlign: TextAlign.center,
            style: TextStyle(fontSize: 13, color: Color(0xFF888888), height: 1.7),
          ),
        ],
      ),
    );
  }
}

/// 消息气泡（带淡入动画）
class _MessageBubble extends StatefulWidget {
  final ChatMessage message;

  const _MessageBubble({required this.message});

  @override
  State<_MessageBubble> createState() => _MessageBubbleState();
}

class _MessageBubbleState extends State<_MessageBubble> {
  @override
  Widget build(BuildContext context) {
    final m = widget.message;
    final isUser = m.role == 'user';
    final isSystem = m.role == 'system';

    // 淡入上移动画（参考网页版 fadeIn）
    final bubble = AnimatedOpacity(
      opacity: 1,
      duration: const Duration(milliseconds: 250),
      curve: Curves.easeOut,
      child: TweenAnimationBuilder<double>(
        tween: Tween(begin: 0, end: 1),
        duration: const Duration(milliseconds: 250),
        curve: Curves.easeOut,
        builder: (context, v, child) => Transform.translate(
          offset: Offset(0, 8 * (1 - v)),
          child: Opacity(opacity: v, child: child),
        ),
        child: _buildContent(context, isUser, isSystem),
      ),
    );
    return Padding(
      padding: const EdgeInsets.only(bottom: 12),
      child: bubble,
    );
  }

  Widget _buildContent(BuildContext context, bool isUser, bool isSystem) {
    final m = widget.message;
    if (isSystem) {
      return Row(
        mainAxisAlignment: MainAxisAlignment.center,
        children: [
          Flexible(
            child: Container(
              padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 6),
              decoration: BoxDecoration(
                color: const Color(0xFFF7F7F7),
                borderRadius: BorderRadius.circular(8),
              ),
              child: Text(
                m.content,
                style: const TextStyle(
                    fontSize: 12, color: Color(0xFF888888)),
              ),
            ),
          ),
        ],
      );
    }

    return Align(
      alignment: isUser ? Alignment.centerRight : Alignment.centerLeft,
      child: Container(
        padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 10),
        constraints: BoxConstraints(
            maxWidth: Responsive.maxBubbleWidth(context)),
        decoration: BoxDecoration(
          color: isUser ? const Color(0xFF1A1A1A) : Colors.white,
          border: isUser
              ? null
              : Border.all(color: const Color(0xFFE0E0E0)),
          borderRadius: BorderRadius.only(
            topLeft: const Radius.circular(12),
            topRight: const Radius.circular(12),
            bottomLeft: Radius.circular(isUser ? 12 : 2),
            bottomRight: Radius.circular(isUser ? 2 : 12),
          ),
        ),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            if (m.thinking != null && m.thinking!.isNotEmpty)
              _ThinkingBlock(
                  thinking: m.thinking!, dark: isUser),
            if (m.imagePath != null && File(m.imagePath!).existsSync())
              Padding(
                padding: const EdgeInsets.only(bottom: 6),
                child: ClipRRect(
                  borderRadius: BorderRadius.circular(8),
                  child: Image.file(File(m.imagePath!),
                      width: 180, height: 240, fit: BoxFit.cover),
                ),
              ),
            // AI 消息支持 Markdown（标题/列表/代码块/表格等）
            if (isUser || m.content.trim().isEmpty)
              Text(
                m.content,
                style: TextStyle(
                  fontSize: 14,
                  height: 1.6,
                  color: isUser ? Colors.white : const Color(0xFF1A1A1A),
                ),
              )
            else
              MarkdownBody(
                data: m.content,
                selectable: true,
                styleSheet: MarkdownStyleSheet(
                  p: const TextStyle(
                      fontSize: 14,
                      height: 1.6,
                      color: Color(0xFF1A1A1A)),
                  strong: const TextStyle(fontWeight: FontWeight.w700),
                  em: const TextStyle(fontStyle: FontStyle.italic),
                  h1: const TextStyle(
                      fontSize: 18,
                      fontWeight: FontWeight.w700,
                      height: 1.4),
                  h2: const TextStyle(
                      fontSize: 16,
                      fontWeight: FontWeight.w700,
                      height: 1.4),
                  h3: const TextStyle(
                      fontSize: 15,
                      fontWeight: FontWeight.w700,
                      height: 1.4),
                  listBullet: const TextStyle(fontSize: 14),
                  blockquote: const TextStyle(
                      fontSize: 13,
                      color: Color(0xFF888888),
                      fontStyle: FontStyle.italic),
                  code: const TextStyle(
                      fontSize: 12.5,
                      fontFamily: 'monospace',
                      color: Color(0xFFE94560),
                      backgroundColor: Color(0xFFF5F5F5)),
                  codeblockDecoration: BoxDecoration(
                    color: const Color(0xFFF7F7F7),
                    borderRadius: BorderRadius.circular(6),
                  ),
                  codeblockPadding: const EdgeInsets.all(8),
                  tableHead: const TextStyle(fontWeight: FontWeight.w700),
                  tableBorder: TableBorder.all(
                      color: const Color(0xFFE0E0E0)),
                  horizontalRuleDecoration: const BoxDecoration(
                    border: Border(
                      bottom: BorderSide(
                          color: Color(0xFFE0E0E0), width: 1),
                    ),
                  ),
                ),
              ),
          ],
        ),
      ),
    );
  }
}

/// 思考块（点击展开）
class _ThinkingBlock extends StatefulWidget {
  final String thinking;
  final bool dark;

  const _ThinkingBlock({required this.thinking, required this.dark});

  @override
  State<_ThinkingBlock> createState() => _ThinkingBlockState();
}

class _ThinkingBlockState extends State<_ThinkingBlock> {
  // 默认展开：让 AI 的思考内容以流式（打字机）方式实时可见，
  // 用户能看到思考进展，而不是干等"思考（点击展开）"折叠块
  bool _expanded = true;

  @override
  Widget build(BuildContext context) {
    final preview = widget.thinking.length > 120
        ? '${widget.thinking.substring(0, 120)}…'
        : widget.thinking;
    final fg = widget.dark ? Colors.white70 : const Color(0xFF888888);
    return Container(
      margin: const EdgeInsets.only(bottom: 6),
      padding: const EdgeInsets.all(6),
      decoration: BoxDecoration(
        color: widget.dark
            ? Colors.white.withOpacity(0.12)
            : const Color(0xFFF7F7F7),
        borderRadius: BorderRadius.circular(6),
      ),
      child: InkWell(
        onTap: () => setState(() => _expanded = !_expanded),
        borderRadius: BorderRadius.circular(6),
        child: Column(
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            Row(
              children: [
                const Icon(Icons.psychology_outlined,
                    size: 13, color: Color(0xFF9E9E9E)),
                const SizedBox(width: 4),
                Text(
                  '思考${_expanded ? '' : '（点击展开）'}',
                  style: TextStyle(fontSize: 11, color: fg),
                ),
              ],
            ),
            if (_expanded)
              Padding(
                padding: const EdgeInsets.only(top: 4),
                child: Text(widget.thinking,
                    style: TextStyle(fontSize: 11, color: fg)),
              )
            else
              Padding(
                padding: const EdgeInsets.only(top: 4),
                child: Text(preview, style: TextStyle(fontSize: 11, color: fg)),
              ),
          ],
        ),
      ),
    );
  }
}

/// 打字指示器（三点跳动动画）
class _TypingIndicator extends StatefulWidget {
  const _TypingIndicator();

  @override
  State<_TypingIndicator> createState() => _TypingIndicatorState();
}

class _TypingIndicatorState extends State<_TypingIndicator>
    with SingleTickerProviderStateMixin {
  late final AnimationController _controller = AnimationController(
    vsync: this,
    duration: const Duration(milliseconds: 1200),
  )..repeat();

  @override
  void dispose() {
    _controller.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return Align(
      alignment: Alignment.centerLeft,
      child: Padding(
        padding: const EdgeInsets.only(bottom: 12),
        child: Row(
          mainAxisSize: MainAxisSize.min,
          children: List.generate(3, (i) {
            return AnimatedBuilder(
              animation: _controller,
              builder: (context, child) {
                final phase = (_controller.value * 3 - i) % 1;
                final dy = phase < 0.33 ? -5 * (phase / 0.33) : 0.0;
                final opacity = phase < 0.66 ? 0.4 + 0.6 * (phase / 0.66) : 1.0;
                return Transform.translate(
                  offset: Offset(0, dy),
                  child: Opacity(
                    opacity: opacity.clamp(0.3, 1.0),
                    child: Container(
                      width: 6,
                      height: 6,
                      margin: const EdgeInsets.symmetric(horizontal: 2),
                      decoration: const BoxDecoration(
                        color: Color(0xFFBBBBBB),
                        shape: BoxShape.circle,
                      ),
                    ),
                  ),
                );
              },
            );
          }),
        ),
      ),
    );
  }
}