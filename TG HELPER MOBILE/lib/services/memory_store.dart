import 'dart:convert';

import 'package:path/path.dart' as p;
import 'package:sqflite/sqflite.dart';

/// 本地记忆存储（SQLite）
/// - conversations: 聊天记录（按人格隔离）
/// - long_term: 长期记忆条目（按人格隔离）
class MemoryStore {
  static final MemoryStore instance = MemoryStore._();

  MemoryStore._();

  Database? _db;
  bool _initialized = false;

  Future<Database> get _database async {
    if (_initialized && _db != null) return _db!;
    final dir = await getDatabasesPath();
    final path = p.join(dir, 'tg_helper_mobile.db');
    _db = await openDatabase(
      path,
      version: 1,
      onCreate: (db, version) async {
        await db.execute('''
          CREATE TABLE IF NOT EXISTS conversations (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            persona TEXT NOT NULL,
            role TEXT NOT NULL,
            content TEXT NOT NULL,
            image_path TEXT,
            ts TEXT NOT NULL
          )
        ''');
        await db.execute('''
          CREATE TABLE IF NOT EXISTS long_term (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            persona TEXT NOT NULL,
            content TEXT NOT NULL UNIQUE,
            created_at TEXT NOT NULL
          )
        ''');
      },
    );
    _initialized = true;
    return _db!;
  }

  // ==================== 对话记录 ====================

  Future<void> addMessage({
    required String persona,
    required String role,
    required String content,
    String? imagePath,
  }) async {
    final db = await _database;
    await db.insert('conversations', {
      'persona': persona,
      'role': role,
      'content': content,
      'image_path': imagePath,
      'ts': DateTime.now().toIso8601String(),
    });
  }

  /// 获取最近 N 条对话（按时间倒序后反转）
  Future<List<Map<String, dynamic>>> getRecentMessages(
      String persona, int limit) async {
    final db = await _database;
    final rows = await db.query(
      'conversations',
      where: 'persona = ?',
      whereArgs: [persona],
      orderBy: 'id DESC',
      limit: limit,
    );
    return rows.reversed.toList();
  }

  /// 清空当前人格的对话
  Future<void> clearConversation(String persona) async {
    final db = await _database;
    await db.delete('conversations', where: 'persona = ?', whereArgs: [persona]);
  }

  /// 获取对话总数
  Future<int> countConversations(String persona) async {
    final db = await _database;
    final count = Sqflite.firstIntValue(await db.rawQuery(
        'SELECT COUNT(*) FROM conversations WHERE persona = ?', [persona]));
    return count ?? 0;
  }

  /// 删除单条对话记录（短期记忆）
  Future<void> deleteMessage(String persona, int id) async {
    final db = await _database;
    await db.delete(
      'conversations',
      where: 'id = ? AND persona = ?',
      whereArgs: [id, persona],
    );
  }

  /// 修改单条对话内容（短期记忆编辑）
  Future<void> updateMessage(String persona, int id, String content) async {
    final db = await _database;
    await db.update(
      'conversations',
      {'content': content},
      where: 'id = ? AND persona = ?',
      whereArgs: [id, persona],
    );
  }

  // ==================== 长期记忆 ====================

  Future<void> addLongTerm(String persona, String content) async {
    final db = await _database;
    try {
      await db.insert('long_term', {
        'persona': persona,
        'content': content.trim(),
        'created_at': DateTime.now().toIso8601String(),
      });
    } catch (e) {
      // UNIQUE 冲突说明已存在，忽略
    }
  }

  Future<List<String>> getLongTerm(String persona) async {
    final db = await _database;
    final rows = await db.query(
      'long_term',
      where: 'persona = ?',
      whereArgs: [persona],
      orderBy: 'id DESC',
      limit: 200,
    );
    return rows.map((r) => r['content'] as String).toList();
  }

  /// 导出长期记忆（供同步到电脑）
  Future<List<String>> exportLongTerm(String persona) async {
    final db = await _database;
    final rows = await db.query(
      'long_term',
      where: 'persona = ?',
      whereArgs: [persona],
    );
    return rows.map((r) => r['content'] as String).toList();
  }

  /// 导入长期记忆（来自电脑，按条目去重）
  Future<int> importLongTerm(String persona, List<String> entries) async {
    final db = await _database;
    var imported = 0;
    for (final entry in entries) {
      final text = entry.trim();
      if (text.isEmpty) continue;
      final count = Sqflite.firstIntValue(await db.rawQuery(
          'SELECT COUNT(*) FROM long_term WHERE persona = ? AND content = ?',
          [persona, text]));
      if (count == 0) {
        await db.insert('long_term', {
          'persona': persona,
          'content': text,
          'created_at': DateTime.now().toIso8601String(),
        });
        imported++;
      }
    }
    return imported;
  }

  Future<void> clearLongTerm(String persona) async {
    final db = await _database;
    await db.delete('long_term', where: 'persona = ?', whereArgs: [persona]);
  }

  /// 长期记忆详细列表（含 id 与创建时间，供记忆管理页展示）
  Future<List<Map<String, dynamic>>> getLongTermDetailed(String persona) async {
    final db = await _database;
    return db.query(
      'long_term',
      where: 'persona = ?',
      whereArgs: [persona],
      orderBy: 'id DESC',
    );
  }

  /// 删除单条长期记忆
  Future<void> deleteLongTerm(String persona, int id) async {
    final db = await _database;
    await db.delete(
      'long_term',
      where: 'id = ? AND persona = ?',
      whereArgs: [id, persona],
    );
  }

  /// 记忆统计
  Future<Map<String, int>> getStats(String persona) async {
    final db = await _database;
    final lt = Sqflite.firstIntValue(await db.rawQuery(
            'SELECT COUNT(*) FROM long_term WHERE persona = ?', [persona])) ??
        0;
    final conv = await countConversations(persona);
    return {'long_term': lt, 'conversations': conv};
  }

  /// 获取所有人格（用于记忆管理页切换）
  Future<List<String>> getPersonas() async {
    final db = await _database;
    final rows = await db.rawQuery(
        'SELECT DISTINCT persona FROM long_term UNION SELECT DISTINCT persona FROM conversations');
    final list = rows.map((r) => r['persona'] as String).toSet().toList();
    list.sort();
    if (!list.contains('TGAI')) list.insert(0, 'TGAI');
    return list;
  }

  // ==================== 记忆导入导出（与电脑 export_json 格式兼容） ====================

  /// 导出记忆 JSON（格式与电脑版 memory.export_json 一致，可直接导入电脑）
  Future<String> exportMemoryJson(String persona) async {
    final longTerm = await exportLongTerm(persona);
    final recent = await getRecentMessages(persona, 50);
    final shortTerm = recent
        .map((m) =>
            '[${m['ts']}] ${m['role']}: ${m['content']}')
        .toList();
    final core = StringBuffer();
    core.writeln('【核心记忆】当前人格: $persona');
    for (final e in longTerm.take(50)) {
      core.writeln('- $e');
    }
    return jsonEncode({
      'persona': persona,
      'long_term': longTerm,
      'core_memory': core.toString(),
      'summaries': <String>[],
      'short_term': shortTerm,
      'exported_at': DateTime.now().toIso8601String(),
    });
  }

  /// 导入记忆 JSON（兼容电脑导出格式），返回导入统计
  Future<Map<String, int>> importMemoryJson(
      String persona, String jsonStr) async {
    final data = jsonDecode(jsonStr);
    if (data is! Map) throw const FormatException('JSON 格式错误，顶层必须是对象');
    final imported = {'long_term': 0, 'short_term': 0, 'skipped': 0};

    // 长期记忆
    final longTerm = (data['long_term'] as List?)
            ?.map((e) => e.toString())
            .toList() ??
        [];
    imported['long_term'] = await importLongTerm(persona, longTerm);

    // 核心记忆（电脑格式："- 文本 (记录于 ...)" 或 "【核心记忆】" 等），逐行提取条目
    final core = (data['core_memory'] as String?) ?? '';
    if (core.isNotEmpty) {
      final coreEntries = core
          .split('\n')
          .map((l) {
            final line = l.trim();
            if (line.isEmpty || line.startsWith('【')) return '';
            // 去掉 "- " 前缀与 "(记录于...)" 后缀
            var body = line.replaceFirst(RegExp(r'^[-•*]\s*'), '');
            final suffix = RegExp(r'\s*\(记录于.*?\)\s*$').firstMatch(body);
            if (suffix != null) body = body.substring(0, suffix.start);
            return body.trim();
          })
          .where((l) => l.isNotEmpty)
          .toList();
      imported['long_term'] =
          imported['long_term']! + await importLongTerm(persona, coreEntries);
    }

    // 短期记忆（电脑格式："[时间] role: content" 行，仅统计不写入对话表）
    final shortTerm = (data['short_term'] as List?)
            ?.map((e) => e.toString())
            .toList() ??
        [];
    imported['short_term'] = shortTerm.length;

    return imported;
  }

  /// 构建记忆上下文文本（供 LLM 使用）
  Future<String> buildMemoryContext(String persona) async {
    final entries = await getLongTerm(persona);
    if (entries.isEmpty) return '';
    final sb = StringBuffer();
    sb.writeln('【长期记忆】');
    for (final e in entries.take(50)) {
      sb.writeln('- $e');
    }
    return sb.toString();
  }
}