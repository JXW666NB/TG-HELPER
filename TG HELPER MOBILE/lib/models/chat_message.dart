/// 聊天消息模型
class ChatMessage {
  final String role; // user / assistant / system
  final String content;
  final DateTime timestamp;
  final String? imagePath; // 本地图片路径（用户拍照/截图）
  final String? thinking; // AI 思考内容

  const ChatMessage({
    required this.role,
    required this.content,
    required this.timestamp,
    this.imagePath,
    this.thinking,
  });

  ChatMessage copyWith({
    String? role,
    String? content,
    DateTime? timestamp,
    String? imagePath,
    String? thinking,
  }) {
    return ChatMessage(
      role: role ?? this.role,
      content: content ?? this.content,
      timestamp: timestamp ?? this.timestamp,
      imagePath: imagePath ?? this.imagePath,
      thinking: thinking ?? this.thinking,
    );
  }

  factory ChatMessage.fromJson(Map<String, dynamic> json) {
    return ChatMessage(
      role: json['role'] as String,
      content: json['content'] as String,
      timestamp: DateTime.tryParse(json['ts'] as String? ?? '') ??
          DateTime.now(),
      imagePath: json['image_path'] as String?,
      thinking: json['thinking'] as String?,
    );
  }

  Map<String, dynamic> toJson() => {
        'role': role,
        'content': content,
        'ts': timestamp.toIso8601String(),
        'image_path': imagePath,
        'thinking': thinking,
      };
}

/// 人格模型
class Persona {
  final String name;
  final String prompt;
  final String assetKey;

  const Persona({required this.name, required this.prompt, required this.assetKey});

  factory Persona.fromAsset(String name, String prompt) {
    return Persona(name: name, prompt: prompt, assetKey: 'assets/personas/$name.txt');
  }
}