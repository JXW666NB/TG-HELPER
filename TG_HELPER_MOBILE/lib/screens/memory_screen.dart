import 'package:flutter/material.dart';
import 'package:flutter/services.dart';

import '../services/memory_store.dart';
import '../services/native_bridge.dart';

/// 记忆管理界面
/// 与电脑版记忆机制对齐：长期记忆 + 短期记忆（对话），支持 JSON 导入导出互通
class MemoryScreen extends StatefulWidget {
  const MemoryScreen({super.key});

  @override
  State<MemoryScreen> createState() => _MemoryScreenState();
}

class _MemoryScreenState extends State<MemoryScreen> {
  List<String> _personas = ['TGAI'];
  String _persona = 'TGAI';
  String _tab = 'lt'; // lt=长期记忆 / st=短期记忆
  List<Map<String, dynamic>> _longTerm = [];
  List<Map<String, dynamic>> _shortTerm = [];
  int _conversationCount = 0;
  bool _loading = true;
  bool _busy = false;

  @override
  void initState() {
    super.initState();
    _load();
  }

  Future<void> _load() async {
    setState(() => _loading = true);
    final personas = await MemoryStore.instance.getPersonas();
    final persona = _personas.contains(_persona)
        ? _persona
        : (personas.isNotEmpty ? personas.first : 'TGAI');
    if (!mounted) return;
    setState(() {
      _personas = personas;
      _persona = persona;
    });
    await _loadData();
    if (mounted) setState(() => _loading = false);
  }

  Future<void> _loadData() async {
    final lt = await MemoryStore.instance.getLongTermDetailed(_persona);
    final st = await MemoryStore.instance.getRecentMessages(_persona, 100);
    final stats = await MemoryStore.instance.getStats(_persona);
    if (!mounted) return;
    setState(() {
      _longTerm = lt;
      _shortTerm = st;
      _conversationCount = stats['conversations'] ?? 0;
    });
  }

  Future<void> _switchPersona(String? v) async {
    if (v == null || v == _persona) return;
    setState(() => _persona = v);
    await _loadData();
  }

  // ==================== 长期记忆 ====================

  Future<void> _addMemory() async {
    final ctrl = TextEditingController();
    final ok = await showDialog<bool>(
      context: context,
      builder: (context) => AlertDialog(
        backgroundColor: Colors.white,
        title: const Text('添加长期记忆',
            style: TextStyle(fontSize: 16, fontWeight: FontWeight.w700)),
        content: TextField(
          controller: ctrl,
          autofocus: true,
          maxLines: 3,
          decoration: const InputDecoration(
            hintText: '输入想让 AI 长期记住的内容',
            hintStyle: TextStyle(color: Color(0xFFBBBBBB)),
          ),
        ),
        actions: [
          TextButton(
            onPressed: () => Navigator.pop(context, false),
            child: const Text('取消', style: TextStyle(color: Color(0xFF888888))),
          ),
          TextButton(
            onPressed: () => Navigator.pop(context, true),
            child: const Text('保存', style: TextStyle(color: Color(0xFF1A1A1A))),
          ),
        ],
      ),
    );
    if (ok != true) return;
    final text = ctrl.text.trim();
    if (text.isEmpty) {
      _toast('内容不能为空');
      return;
    }
    await MemoryStore.instance.addLongTerm(_persona, text);
    await _loadData();
    _toast('已添加长期记忆');
  }

  Future<void> _deleteMemory(int id) async {
    await MemoryStore.instance.deleteLongTerm(_persona, id);
    await _loadData();
    _toast('已删除该记忆');
  }

  Future<void> _clearMemory() async {
    final ok = await _confirm(
      title: '清空长期记忆',
      message: '确定要清空人格「$_persona」的全部长期记忆吗？此操作不可恢复。',
      confirmText: '清空',
    );
    if (ok != true) return;
    await MemoryStore.instance.clearLongTerm(_persona);
    await _loadData();
    _toast('已清空长期记忆');
  }

  // ==================== 短期记忆（对话记录） ====================

  Future<void> _editMessage(Map<String, dynamic> m) async {
    final ctrl = TextEditingController(text: m['content'] as String? ?? '');
    final ok = await showDialog<bool>(
      context: context,
      builder: (context) => AlertDialog(
        backgroundColor: Colors.white,
        title: const Text('编辑短期记忆',
            style: TextStyle(fontSize: 16, fontWeight: FontWeight.w700)),
        content: TextField(
          controller: ctrl,
          maxLines: 4,
          decoration: const InputDecoration(
            hintText: '修改对话内容',
            hintStyle: TextStyle(color: Color(0xFFBBBBBB)),
          ),
        ),
        actions: [
          TextButton(
            onPressed: () => Navigator.pop(context, false),
            child: const Text('取消', style: TextStyle(color: Color(0xFF888888))),
          ),
          TextButton(
            onPressed: () => Navigator.pop(context, true),
            child: const Text('保存', style: TextStyle(color: Color(0xFF1A1A1A))),
          ),
        ],
      ),
    );
    if (ok != true) return;
    final text = ctrl.text.trim();
    if (text.isEmpty) {
      _toast('内容不能为空');
      return;
    }
    await MemoryStore.instance
        .updateMessage(_persona, m['id'] as int, text);
    await _loadData();
    _toast('已保存修改');
  }

  Future<void> _deleteMessage(Map<String, dynamic> m) async {
    await MemoryStore.instance.deleteMessage(_persona, m['id'] as int);
    await _loadData();
    _toast('已删除该条对话');
  }

  Future<void> _clearChat() async {
    final ok = await _confirm(
      title: '清空短期记忆',
      message: '确定要清空人格「$_persona」的全部对话记录吗？此操作不可恢复。',
      confirmText: '清空',
    );
    if (ok != true) return;
    await MemoryStore.instance.clearConversation(_persona);
    await _loadData();
    _toast('已清空对话记录');
  }

  // ==================== 导出 / 导入 ====================

  Future<void> _exportMemory() async {
    setState(() => _busy = true);
    String json;
    try {
      json = await MemoryStore.instance.exportMemoryJson(_persona);
    } catch (e) {
      _toast('导出失败: $e');
      return;
    } finally {
      if (mounted) setState(() => _busy = false);
    }
    if (!mounted) return;

    final action = await showDialog<String>(
      context: context,
      builder: (context) => AlertDialog(
        backgroundColor: Colors.white,
        title: const Text('导出记忆',
            style: TextStyle(fontSize: 16, fontWeight: FontWeight.w700)),
        content: SizedBox(
          width: double.maxFinite,
          child: Column(
            mainAxisSize: MainAxisSize.min,
            children: [
              const Align(
                alignment: Alignment.centerLeft,
                child: Text('JSON 已生成（兼容电脑版记忆格式，可直接在电脑端导入）',
                    style: TextStyle(fontSize: 12, color: Color(0xFF888888))),
              ),
              const SizedBox(height: 8),
              Flexible(
                child: Container(
                  width: double.maxFinite,
                  padding: const EdgeInsets.all(10),
                  decoration: BoxDecoration(
                    color: const Color(0xFFF7F7F7),
                    borderRadius: BorderRadius.circular(8),
                  ),
                  child: SingleChildScrollView(
                    child: Text(json,
                        style: const TextStyle(
                            fontSize: 11, color: Color(0xFF555555), height: 1.5)),
                  ),
                ),
              ),
            ],
          ),
        ),
        actions: [
          TextButton(
            onPressed: () => Navigator.pop(context, 'copy'),
            child: const Text('复制', style: TextStyle(color: Color(0xFF1A1A1A))),
          ),
          TextButton(
            onPressed: () => Navigator.pop(context, 'share'),
            child: const Text('分享文件', style: TextStyle(color: Color(0xFF1A1A1A))),
          ),
          TextButton(
            onPressed: () => Navigator.pop(context),
            child: const Text('关闭', style: TextStyle(color: Color(0xFF888888))),
          ),
        ],
      ),
    );
    if (!mounted) return;
    if (action == 'copy') {
      await Clipboard.setData(ClipboardData(text: json));
      _toast('已复制到剪贴板');
    } else if (action == 'share') {
      final r = await NativeBridge.shareFile(
        title: '导出记忆',
        fileName: 'tg_helper_memory_$_persona.json',
        content: json,
      );
      _toast(r.startsWith('SUCCESS') ? '已打开分享面板' : r);
    }
  }

  Future<void> _importMemory() async {
    final ctrl = TextEditingController();
    final ok = await showDialog<bool>(
      context: context,
      builder: (context) => AlertDialog(
        backgroundColor: Colors.white,
        title: const Text('导入记忆',
            style: TextStyle(fontSize: 16, fontWeight: FontWeight.w700)),
        content: Column(
          mainAxisSize: MainAxisSize.min,
          children: [
            const Align(
              alignment: Alignment.centerLeft,
              child: Text('粘贴电脑端导出的记忆 JSON（或任意含 long_term 字段的 JSON）',
                  style: TextStyle(fontSize: 12, color: Color(0xFF888888))),
            ),
            const SizedBox(height: 8),
            TextField(
              controller: ctrl,
              maxLines: 6,
              decoration: const InputDecoration(
                hintText: '{"persona":"TGAI","long_term":[...],...}',
                hintStyle: TextStyle(color: Color(0xFFBBBBBB)),
              ),
            ),
          ],
        ),
        actions: [
          TextButton(
            onPressed: () => Navigator.pop(context, false),
            child: const Text('取消', style: TextStyle(color: Color(0xFF888888))),
          ),
          TextButton(
            onPressed: () => Navigator.pop(context, true),
            child: const Text('导入', style: TextStyle(color: Color(0xFF1A1A1A))),
          ),
        ],
      ),
    );
    if (ok != true) return;
    final json = ctrl.text.trim();
    if (json.isEmpty) {
      _toast('JSON 不能为空');
      return;
    }
    setState(() => _busy = true);
    String msg;
    try {
      final result = await MemoryStore.instance.importMemoryJson(_persona, json);
      msg = '导入完成: 新增长期记忆 ${result['long_term']} 条，短期记忆 ${result['short_term']} 条';
      await _loadData();
    } catch (e) {
      msg = '导入失败: $e';
    } finally {
      if (mounted) setState(() => _busy = false);
    }
    _toast(msg);
  }

  Future<bool?> _confirm(
      {required String title, required String message, required String confirmText}) {
    return showDialog<bool>(
      context: context,
      builder: (context) => AlertDialog(
        backgroundColor: Colors.white,
        title: Text(title,
            style: const TextStyle(fontSize: 16, fontWeight: FontWeight.w700)),
        content: Text(message,
            style: const TextStyle(fontSize: 13, color: Color(0xFF555555))),
        actions: [
          TextButton(
            onPressed: () => Navigator.pop(context, false),
            child: const Text('取消', style: TextStyle(color: Color(0xFF888888))),
          ),
          TextButton(
            onPressed: () => Navigator.pop(context, true),
            child: Text(confirmText,
                style: const TextStyle(color: Color(0xFFE94560))),
          ),
        ],
      ),
    );
  }

  void _toast(String msg) {
    if (!mounted) return;
    ScaffoldMessenger.of(context).showSnackBar(SnackBar(content: Text(msg)));
  }

  String _formatTime(String iso) {
    if (iso.isEmpty) return '';
    try {
      final t = DateTime.parse(iso).toLocal();
      return '${t.year}-${t.month.toString().padLeft(2, '0')}-${t.day.toString().padLeft(2, '0')} '
          '${t.hour.toString().padLeft(2, '0')}:${t.minute.toString().padLeft(2, '0')}';
    } catch (e) {
      return iso.length > 16 ? iso.substring(0, 16) : iso;
    }
  }

  String _roleName(String role) {
    switch (role) {
      case 'user':
        return '用户';
      case 'assistant':
        return 'AI';
      default:
        return '系统';
    }
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text('记忆管理')),
      body: Center(
        child: ConstrainedBox(
          constraints: const BoxConstraints(maxWidth: 760),
          child: Column(
            children: [
              // 人格切换 + 统计
              Padding(
                padding: const EdgeInsets.fromLTRB(16, 8, 16, 4),
                child: Row(
                  children: [
                    Expanded(
                      child: DropdownButtonFormField<String>(
                        value: _persona,
                        decoration: const InputDecoration(
                          labelText: '当前人格',
                          isDense: true,
                        ),
                        items: _personas
                            .map((e) =>
                                DropdownMenuItem(value: e, child: Text(e)))
                            .toList(),
                        onChanged: _switchPersona,
                      ),
                    ),
                    const SizedBox(width: 12),
                    _statCard(
                        _tab == 'lt' ? '长期记忆' : '对话',
                        _tab == 'lt' ? _longTerm.length : _conversationCount),
                  ],
                ),
              ),

              // Tab 切换（长期记忆 / 短期记忆）
              Padding(
                padding: const EdgeInsets.fromLTRB(16, 4, 16, 4),
                child: Row(
                  children: [
                    Expanded(
                      child: _tabButton('长期记忆', 'lt'),
                    ),
                    const SizedBox(width: 8),
                    Expanded(
                      child: _tabButton('短期记忆', 'st'),
                    ),
                  ],
                ),
              ),

              if (_tab == 'lt') _buildLongTermBar(),

              Expanded(
                child: _loading
                    ? const Center(child: CircularProgressIndicator())
                    : _tab == 'lt'
                        ? _buildLongTermList()
                        : _buildShortTermList(),
              ),
            ],
          ),
        ),
      ),
    );
  }

  Widget _tabButton(String label, String value) {
    final selected = _tab == value;
    return GestureDetector(
      onTap: () => setState(() => _tab = value),
      child: AnimatedContainer(
        duration: const Duration(milliseconds: 200),
        padding: const EdgeInsets.symmetric(vertical: 9),
        decoration: BoxDecoration(
          color: selected ? const Color(0xFF1A1A1A) : Colors.white,
          borderRadius: BorderRadius.circular(8),
          border: Border.all(color: const Color(0xFFE0E0E0)),
        ),
        child: Text(
          label,
          textAlign: TextAlign.center,
          style: TextStyle(
            fontSize: 13.5,
            fontWeight: FontWeight.w600,
            color: selected ? Colors.white : const Color(0xFF555555),
          ),
        ),
      ),
    );
  }

  Widget _statCard(String label, int count) {
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 10),
      decoration: BoxDecoration(
        color: const Color(0xFFF7F7F7),
        borderRadius: BorderRadius.circular(10),
        border: Border.all(color: const Color(0xFFE0E0E0)),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        mainAxisSize: MainAxisSize.min,
        children: [
          Text('$count',
              style: const TextStyle(
                  fontSize: 18,
                  fontWeight: FontWeight.w800,
                  color: Color(0xFF1A1A1A))),
          Text(label,
              style: const TextStyle(fontSize: 11, color: Color(0xFF888888))),
        ],
      ),
    );
  }

  // ==================== 长期记忆 UI ====================

  Widget _buildLongTermBar() {
    return Padding(
      padding: const EdgeInsets.fromLTRB(16, 4, 16, 4),
      child: Row(
        children: [
          Expanded(
            child: OutlinedButton.icon(
              onPressed: _addMemory,
              icon: const Icon(Icons.add, size: 18),
              label: const Text('添加记忆'),
            ),
          ),
          const SizedBox(width: 8),
          Expanded(
            child: OutlinedButton.icon(
              onPressed: _exportMemory,
              icon: const Icon(Icons.upload_outlined, size: 18),
              label: const Text('导出 JSON'),
            ),
          ),
          const SizedBox(width: 8),
          Expanded(
            child: OutlinedButton.icon(
              onPressed: _importMemory,
              icon: const Icon(Icons.download_outlined, size: 18),
              label: const Text('导入 JSON'),
            ),
          ),
        ],
      ),
    );
  }

  Widget _buildLongTermList() {
    if (_longTerm.isEmpty) {
      return const Center(
        child: Text('暂无长期记忆，点击「添加记忆」记录重要信息',
            style: TextStyle(fontSize: 13, color: Color(0xFFBBBBBB))),
      );
    }
    return Column(
      children: [
        Padding(
          padding: const EdgeInsets.fromLTRB(16, 0, 16, 4),
          child: Row(
            children: [
              const Expanded(
                child: Text('长期记忆（AI 会将这些内容写入对话上下文）',
                    style: TextStyle(fontSize: 12, color: Color(0xFF888888))),
              ),
              if (_busy)
                const SizedBox(
                    width: 14, height: 14,
                    child: CircularProgressIndicator(strokeWidth: 2)),
              TextButton(
                onPressed: _clearMemory,
                child: const Text('清空',
                    style: TextStyle(fontSize: 12, color: Color(0xFFE94560))),
              ),
            ],
          ),
        ),
        Expanded(
          child: ListView.separated(
            padding: const EdgeInsets.fromLTRB(16, 4, 16, 16),
            itemCount: _longTerm.length,
            separatorBuilder: (_, __) => const SizedBox(height: 8),
            itemBuilder: (context, index) {
              final item = _longTerm[index];
              return _MemoryCard(
                content: item['content'] as String? ?? '',
                time: _formatTime(item['created_at'] as String? ?? ''),
                onDelete: () => _deleteMemory(item['id'] as int),
              );
            },
          ),
        ),
      ],
    );
  }

  // ==================== 短期记忆 UI ====================

  Widget _buildShortTermList() {
    if (_shortTerm.isEmpty) {
      return const Center(
        child: Text('暂无对话记录，去 CHAT 页和 AI 聊几句吧',
            style: TextStyle(fontSize: 13, color: Color(0xFFBBBBBB))),
      );
    }
    return Column(
      children: [
        Padding(
          padding: const EdgeInsets.fromLTRB(16, 0, 16, 4),
          child: Row(
            children: [
              const Expanded(
                child: Text('短期记忆（最近对话记录，点击可编辑）',
                    style: TextStyle(fontSize: 12, color: Color(0xFF888888))),
              ),
              if (_busy)
                const SizedBox(
                    width: 14, height: 14,
                    child: CircularProgressIndicator(strokeWidth: 2)),
              TextButton(
                onPressed: _clearChat,
                child: const Text('清空',
                    style: TextStyle(fontSize: 12, color: Color(0xFFE94560))),
              ),
            ],
          ),
        ),
        Expanded(
          child: ListView.separated(
            padding: const EdgeInsets.fromLTRB(16, 4, 16, 16),
            itemCount: _shortTerm.length,
            separatorBuilder: (_, __) => const SizedBox(height: 8),
            itemBuilder: (context, index) {
              final m = _shortTerm[index];
              final role = m['role'] as String? ?? 'user';
              final isUser = role == 'user';
              return _ShortTermCard(
                role: _roleName(role),
                isUser: isUser,
                content: m['content'] as String? ?? '',
                time: _formatTime(m['ts'] as String? ?? ''),
                onEdit: () => _editMessage(m),
                onDelete: () => _deleteMessage(m),
              );
            },
          ),
        ),
      ],
    );
  }
}

/// 单条长期记忆卡片
class _MemoryCard extends StatelessWidget {
  final String content;
  final String time;
  final VoidCallback onDelete;

  const _MemoryCard({
    required this.content,
    required this.time,
    required this.onDelete,
  });

  @override
  Widget build(BuildContext context) {
    return Container(
      padding: const EdgeInsets.fromLTRB(12, 10, 4, 10),
      decoration: BoxDecoration(
        color: Colors.white,
        borderRadius: BorderRadius.circular(10),
        border: Border.all(color: const Color(0xFFE0E0E0)),
      ),
      child: Row(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Expanded(
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Text(content,
                    style: const TextStyle(
                        fontSize: 13.5, color: Color(0xFF1A1A1A), height: 1.5)),
                if (time.isNotEmpty)
                  Padding(
                    padding: const EdgeInsets.only(top: 4),
                    child: Text(time,
                        style: const TextStyle(
                            fontSize: 11, color: Color(0xFFAAAAAA))),
                  ),
              ],
            ),
          ),
          IconButton(
            onPressed: onDelete,
            icon: const Icon(Icons.delete_outline,
                size: 18, color: Color(0xFFBBBBBB)),
            visualDensity: VisualDensity.compact,
          ),
        ],
      ),
    );
  }
}

/// 单条短期记忆（对话）卡片，支持编辑/删除
class _ShortTermCard extends StatelessWidget {
  final String role;
  final bool isUser;
  final String content;
  final String time;
  final VoidCallback onEdit;
  final VoidCallback onDelete;

  const _ShortTermCard({
    required this.role,
    required this.isUser,
    required this.content,
    required this.time,
    required this.onEdit,
    required this.onDelete,
  });

  @override
  Widget build(BuildContext context) {
    return Container(
      padding: const EdgeInsets.fromLTRB(12, 8, 4, 8),
      decoration: BoxDecoration(
        color: Colors.white,
        borderRadius: BorderRadius.circular(10),
        border: Border.all(color: const Color(0xFFE0E0E0)),
      ),
      child: Row(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Container(
            margin: const EdgeInsets.only(right: 8, top: 2),
            padding: const EdgeInsets.symmetric(horizontal: 6, vertical: 2),
            decoration: BoxDecoration(
              color: isUser ? const Color(0xFF1A1A1A) : const Color(0xFFF0F0F0),
              borderRadius: BorderRadius.circular(4),
            ),
            child: Text(role,
                style: TextStyle(
                    fontSize: 10.5,
                    fontWeight: FontWeight.w600,
                    color: isUser ? Colors.white : const Color(0xFF888888))),
          ),
          Expanded(
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Text(content,
                    maxLines: 4,
                    overflow: TextOverflow.ellipsis,
                    style: const TextStyle(
                        fontSize: 13, color: Color(0xFF1A1A1A), height: 1.5)),
                if (time.isNotEmpty)
                  Padding(
                    padding: const EdgeInsets.only(top: 4),
                    child: Text(time,
                        style: const TextStyle(
                            fontSize: 11, color: Color(0xFFAAAAAA))),
                  ),
              ],
            ),
          ),
          IconButton(
            onPressed: onEdit,
            icon: const Icon(Icons.edit_outlined,
                size: 17, color: Color(0xFFAAAAAA)),
            visualDensity: VisualDensity.compact,
          ),
          IconButton(
            onPressed: onDelete,
            icon: const Icon(Icons.delete_outline,
                size: 17, color: Color(0xFFBBBBBB)),
            visualDensity: VisualDensity.compact,
          ),
        ],
      ),
    );
  }
}