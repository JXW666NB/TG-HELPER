# -*- coding: utf-8 -*-
"""
test_native_tools.py —— 工具调用协议端到端测试（不访问外网、不花 API 费用）
==========================================================================

启动一个本地 mock OpenAI 兼容服务，驱动真实的 AIAgent + Tools + Memory：
1. native 单工具调用（流式分片 arguments）
2. native 并行只读调用
3. native 参数 JSON 坏掉 → 错误回传模型
4. native 未知工具 → 错误回传模型
5. native 重复调用保护
6. 端点不支持 tools → 自动回退 JSON 协议
7. 强制 JSON 协议回归
8. native todo_write + 未完成拦截

运行：python tests/test_native_tools.py
"""
import json
import os
import shutil
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from types import SimpleNamespace

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, ROOT)
os.chdir(ROOT)

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    sys.stderr.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

from agent import AIAgent                     # noqa: E402
from memory import Memory                     # noqa: E402
from tools import Tools                       # noqa: E402


# ==================== mock OpenAI 服务 ====================

def _chunk(delta, finish=None):
    return {"choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}


def content_chunks(parts, finish="stop"):
    chunks = [_chunk({"content": p}) for p in parts]
    chunks.append(_chunk({}, finish))
    chunks.append({"choices": [], "usage": {"prompt_tokens": 10, "completion_tokens": 5,
                                            "total_tokens": 15}})
    return chunks


def toolcall_chunks(calls, finish="tool_calls"):
    """calls: [(id, name, arguments_json)]；arguments 故意分两片，验证流式拼接"""
    chunks = []
    for idx, (cid, name, args) in enumerate(calls):
        half = max(1, len(args) // 2)
        chunks.append(_chunk({"tool_calls": [{
            "index": idx, "id": cid, "type": "function",
            "function": {"name": name, "arguments": args[:half]}}]}))
        chunks.append(_chunk({"tool_calls": [{
            "index": idx, "function": {"arguments": args[half:]}}]}))
    chunks.append(_chunk({}, finish))
    return chunks


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def _send_json(self, status, obj):
        raw = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def _send_sse(self, chunks):
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Connection", "close")
        self.end_headers()
        for ch in chunks:
            data = "data: " + json.dumps(ch, ensure_ascii=False) + "\n\n"
            self.wfile.write(data.encode("utf-8"))
            self.wfile.flush()
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()
        self.close_connection = True

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        body = json.loads(self.rfile.read(length).decode("utf-8"))
        st = self.server.state
        st["requests"].append(body)
        scenario = st["scenario"]
        tmp = st["tmp"]
        has_tools = bool(body.get("tools"))
        step = st["step"]
        st["step"] += 1

        if scenario == "unsupported" and has_tools:
            self._send_json(400, {"error": {"message": "tools is not supported by this endpoint",
                                            "type": "invalid_request_error"}})
            return
        if scenario == "unsupported":
            self._send_sse(content_chunks([
                '<think>回退</think>',
                '<final>{"finish": true, "message": "回退成功"}</final>'
            ]))
            return

        if scenario == "json_mode":
            if step == 0:
                payload = json.dumps({"message": "写文件", "action": "write_file",
                                      "action_input": {"filepath": os.path.join(tmp, "json.txt"),
                                                       "content": "json ok"}},
                                     ensure_ascii=False)
                self._send_sse(content_chunks(["<think>写</think>", "<final>" + payload + "</final>"]))
            else:
                self._send_sse(content_chunks([
                    '<final>{"finish": true, "message": "JSON完成"}</final>']))
            return

        def _has_tool_message(req):
            return any(m.get("role") == "tool" for m in req.get("messages", []))

        if scenario == "no_stream_options":
            if has_tools and body.get("stream_options"):
                self._send_json(400, {"error": {"message": "stream_options is not supported"}})
                return
            if has_tools and not _has_tool_message(body):
                args = json.dumps({"path": tmp}, ensure_ascii=False)
                self._send_sse(toolcall_chunks([("call_ns", "list_directory", args)]))
            else:
                self._send_sse(content_chunks(["忽略 stream_options 成功"]))
            return

        if scenario == "midway_unsupported":
            if has_tools and not _has_tool_message(body):
                args = json.dumps({"filepath": os.path.join(tmp, "mid.txt"),
                                   "content": "midway"}, ensure_ascii=False)
                self._send_sse(toolcall_chunks([("call_mid", "write_file", args)]))
            elif has_tools:
                self._send_json(400, {"error": {"message": "tools are not supported here"}})
            else:
                self._send_sse(content_chunks([
                    '<final>{"finish": true, "message": "中途回退成功"}</final>']))
            return

        if scenario == "subagent":
            self._send_sse(content_chunks(["侦察报告：目录里没有文件。"]))
            return

        # ---------- native 场景 ----------
        if scenario == "native_ok":
            if step == 0:
                args = json.dumps({"filepath": os.path.join(tmp, "hello.txt"),
                                   "content": "你好，原生理"}, ensure_ascii=False)
                self._send_sse(toolcall_chunks([("call_w1", "write_file", args)]))
            else:
                self._send_sse(content_chunks(["已生成 ", os.path.join(tmp, "hello.txt")]))
            return

        if scenario == "native_parallel":
            if step == 0:
                a1 = json.dumps({"path": tmp}, ensure_ascii=False)
                a2 = json.dumps({"path": tmp}, ensure_ascii=False)
                self._send_sse(toolcall_chunks(
                    [("call_a", "list_directory", a1), ("call_b", "list_directory", a2)]))
            else:
                self._send_sse(content_chunks(["并行完成"]))
            return

        if scenario == "native_bad_args":
            if step == 0:
                self._send_sse(toolcall_chunks([("call_bad", "write_file", "{not-json")]))
            else:
                self._send_sse(content_chunks(["已收到错误"]))
            return

        if scenario == "native_unknown":
            if step == 0:
                self._send_sse(toolcall_chunks(
                    [("call_u", "no_such_tool", json.dumps({"x": 1}))]))
            else:
                self._send_sse(content_chunks(["未知工具已回传"]))
            return

        if scenario == "native_repeat":
            args = json.dumps({"path": tmp}, ensure_ascii=False)
            self._send_sse(toolcall_chunks([("call_r%d" % step, "list_directory", args)]))
            return

        if scenario == "native_todo":
            if step == 0:
                items = [{"content": "第一步", "status": "pending"},
                         {"content": "第二步", "status": "pending"}]
                self._send_sse(toolcall_chunks(
                    [("call_t0", "todo_write", json.dumps({"items": items}, ensure_ascii=False))]))
            elif step == 1:
                # 清单还有 pending，直接想结束 → 必须被系统拦截
                self._send_sse(content_chunks(["想提前结束"]))
            elif step == 2:
                items = [{"content": "第一步", "status": "done"},
                         {"content": "第二步", "status": "done"}]
                self._send_sse(toolcall_chunks(
                    [("call_t2", "todo_write", json.dumps({"items": items}, ensure_ascii=False))]))
            else:
                self._send_sse(content_chunks(["全部完成"]))
            return

        self._send_json(500, {"error": {"message": "unknown scenario " + scenario}})


def start_server():
    srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    srv.state = {"scenario": "", "step": 0, "requests": [], "tmp": ""}
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    return srv


# ==================== 测试驱动 ====================

def make_agent(base_url, tmp, mode="auto", tool_mode="cloud"):
    cfg = SimpleNamespace(
        ai_api_key="test-key", ai_base_url=base_url, ai_model="mock-model",
        temperature=0.2, max_tokens=512,
        main_model_type=tool_mode, sub_model_type="cloud", local_model="",
        tool_call_mode=mode,
        deepseek_thinking_enabled=False, deepseek_reasoning_effort="high",
        deepseek_context_window=0, model_supports_thinking=False,
        cost_input_per_m=1.0, cost_output_per_m=2.0, cost_cache_per_m=0.02,
        cost_currency="CNY", total_cost_usd=0.0,
        debug_mode=False,
        native_context_budget_chars=300000, tool_result_max_chars=20000,
        current_personality="Test", personality_dir=os.path.join(tmp, "persona"),
        memory_dir=os.path.join(tmp, "memory"), skills_dirs=[],
        tool_confirmation={}, browser_safe_mode=True,
    )
    mem = Memory(os.path.join(tmp, "memory"), persona_name="test")
    tools = Tools(mem, confirm_callback=lambda m: True, output_callback=lambda m: None)
    agent = AIAgent(cfg, mem, tools)
    agent._output_usage_summary = lambda: None  # 测试不写用户配置
    outs, sysouts = [], []
    agent.output_callback = outs.append
    agent.system_output_callback = sysouts.append
    return agent, mem, tools, outs, sysouts


def run_case(name, scenario, prompt, mode="auto", tool_mode="cloud"):
    tmp = tempfile.mkdtemp(prefix="tgtest_")
    srv = start_server()
    srv.state["scenario"] = scenario
    srv.state["tmp"] = tmp
    base = "http://127.0.0.1:%d/v1" % srv.server_address[1]
    try:
        agent, mem, tools, outs, sysouts = make_agent(base, tmp, mode, tool_mode)
        agent.run(prompt)
        return {
            "name": name, "tmp": tmp, "requests": srv.state["requests"],
            "outs": outs, "sysouts": sysouts, "agent": agent, "mem": mem,
            "error": None,
        }
    except Exception as e:
        import traceback
        traceback.print_exc()
        return {"name": name, "tmp": tmp, "requests": srv.state["requests"],
                "outs": [], "sysouts": [], "error": str(e)}
    finally:
        srv.shutdown()
        try:
            mem.shutdown()
        except Exception:
            pass


def check(cond, msg, failures):
    if not cond:
        failures.append(msg)
        print("  [FAIL] " + msg)


def run_subagent_case():
    """子 Agent 端到端：白名单工具 + 原生协议（通过临时替换模块级 config 指向 mock）"""
    tmp = tempfile.mkdtemp(prefix="tgsub_")
    srv = start_server()
    srv.state["scenario"] = "subagent"
    srv.state["tmp"] = tmp
    base = "http://127.0.0.1:%d/v1" % srv.server_address[1]

    import config as config_mod
    import subagents as sub_mod
    import agent as agent_mod

    overrides = {
        "ai_api_key": "x", "ai_base_url": base, "ai_model": "mock-model",
        "main_model_type": "cloud", "tool_call_mode": "native",
        "memory_dir": os.path.join(tmp, "memory"),
        "personality_dir": os.path.join(tmp, "persona"),
        "current_personality": "Test", "skills_dirs": [],
        "deepseek_thinking_enabled": False, "deepseek_reasoning_effort": "high",
        "deepseek_context_window": 0, "temperature": 0.2, "max_tokens": 128,
        "debug_mode": False, "native_context_budget_chars": 300000,
        "tool_result_max_chars": 20000, "cost_input_per_m": 1.0,
        "cost_output_per_m": 2.0, "cost_cache_per_m": 0.01,
        "cost_currency": "CNY", "total_cost_usd": 0.0,
    }
    saved = {}
    for key, value in overrides.items():
        saved[key] = getattr(config_mod.config, key, None)
        setattr(config_mod.config, key, value)

    orig_summary = agent_mod.AIAgent._output_usage_summary
    agent_mod.AIAgent._output_usage_summary = lambda self: None
    mem = None
    try:
        mem = Memory(os.path.join(tmp, "main_mem"), persona_name="Test")
        tools = Tools(mem, confirm_callback=lambda m: True)
        tools.subagent_callback = None
        tools.subagent_depth = 0
        tools.subagent_id = None
        tools.subagent_stop_event = None
        result = sub_mod.run_subagent("侦察兵", "看看当前目录里有什么", tools,
                                      None, None, 0, max_depth=1)
        return {"result": result, "requests": srv.state["requests"], "error": None}
    except Exception as e:
        import traceback
        traceback.print_exc()
        return {"result": "", "requests": srv.state["requests"], "error": str(e)}
    finally:
        agent_mod.AIAgent._output_usage_summary = orig_summary
        for key, value in saved.items():
            try:
                setattr(config_mod.config, key, value)
            except Exception:
                pass
        srv.shutdown()
        if mem is not None:
            try:
                mem.shutdown()
            except Exception:
                pass
        shutil.rmtree(tmp, ignore_errors=True)


def check_schema_basics(failures):
    """schema 生成与 options 展开的纯单元检查（不走 HTTP）"""
    from tool_schema import build_tool_schemas, schemas_fingerprint, validate_tool_schemas

    tmp = tempfile.mkdtemp(prefix="tgschema_")
    mem = Memory(os.path.join(tmp, "memory"), persona_name="schema")
    try:
        tools = Tools(mem, confirm_callback=lambda m: True)
        s1 = build_tool_schemas(tools)
        s2 = build_tool_schemas(tools)
        check(len(s1) > 100, "工具 schema 数量异常: %d" % len(s1), failures)
        check(schemas_fingerprint(s1) == schemas_fingerprint(s2), "schema 不稳定（两次构建不一致）", failures)
        check(not validate_tool_schemas(s1), "schema 校验失败", failures)
        names = [s["function"]["name"] for s in s1]
        check(len(names) == len(set(names)), "schema 工具名重复", failures)
        edit = next((s for s in s1 if s["function"]["name"] == "edit_image"), None)
        check(edit is not None and "options" in edit["function"]["parameters"]["properties"],
              "带 **kwargs 的工具缺少 options 参数", failures)
        agent, _, _, _, _ = make_agent("http://127.0.0.1:1/v1", tmp)
        merged = agent._expand_extra_options(
            "edit_image", {"image_path": "a.png", "options": {"width": 800}})
        check(merged.get("width") == 800 and "options" not in merged, "options 未正确展开", failures)
        untouched = agent._expand_extra_options("read_file", {"filepath": "a.txt", "options": {"x": 1}})
        check("options" in untouched, "普通工具不应展开 options", failures)
    finally:
        mem.shutdown()
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    failures = []
    cases = []

    check_schema_basics(failures)

    r = run_case("native_ok", "native_ok", "生成一个文件")
    cases.append(r)
    reqs = r["requests"]
    print("[native_ok] requests=%d tool_calls=%s" % (
        len(reqs), [m.get("role") for m in reqs[1]["messages"][-2:]]))
    check(r["error"] is None, "native_ok 抛异常: %s" % r["error"], failures)
    check(len(reqs) >= 2 and reqs[0].get("tools"), "首轮请求未携带 tools", failures)
    check(any(s["function"]["name"] == "write_file" for s in reqs[0]["tools"]),
          "tools 里没有 write_file", failures)
    check(os.path.exists(os.path.join(r["tmp"], "hello.txt")), "write_file 未落盘", failures)
    check("已生成" in "".join(r["outs"]), "最终答复未输出", failures)
    # 第二轮必须包含 assistant.tool_calls 与 tool 结果
    msgs = reqs[1]["messages"]
    check(any(m.get("role") == "tool" and m.get("tool_call_id") == "call_w1" for m in msgs),
          "第二轮缺少 tool 结果消息", failures)
    check(any(m.get("role") == "assistant" and m.get("tool_calls") for m in msgs),
          "第二轮缺少 assistant.tool_calls", failures)

    r = run_case("native_parallel", "native_parallel", "并行看两个目录")
    cases.append(r)
    print("[native_parallel] requests=%d" % len(r["requests"]))
    check(r["error"] is None, "parallel 抛异常", failures)
    msgs = r["requests"][1]["messages"]
    tool_msgs = [m for m in msgs if m.get("role") == "tool"]
    check(len(tool_msgs) == 2, "并行结果数量不对: %d" % len(tool_msgs), failures)
    check("并行完成" in "".join(r["outs"]), "并行最终答复缺失", failures)

    r = run_case("native_bad_args", "native_bad_args", "坏参数")
    cases.append(r)
    print("[native_bad_args] tool_msg=%s" % (
        [m.get("content", "")[:40] for m in r["requests"][1]["messages"] if m.get("role") == "tool"]))
    check(r["error"] is None, "bad_args 抛异常", failures)
    tool_text = "".join(m.get("content", "") for m in r["requests"][1]["messages"]
                        if m.get("role") == "tool")
    check("ERROR" in tool_text and "JSON" in tool_text, "坏参数未回传错误", failures)

    r = run_case("native_unknown", "native_unknown", "未知工具")
    cases.append(r)
    check(r["error"] is None, "unknown 抛异常", failures)
    tool_text = "".join(m.get("content", "") for m in r["requests"][1]["messages"]
                        if m.get("role") == "tool")
    check("未知工具" in tool_text, "未知工具未回传错误", failures)

    r = run_case("native_repeat", "native_repeat", "重复调用")
    cases.append(r)
    print("[native_repeat] requests=%d" % len(r["requests"]))
    check(r["error"] is None, "repeat 抛异常", failures)
    check(any("重复" in s for s in r["sysouts"]), "未触发重复调用保护", failures)

    r = run_case("unsupported", "unsupported", "回退测试")
    cases.append(r)
    print("[unsupported] requests=%d" % len(r["requests"]))
    check(r["error"] is None, "fallback 抛异常", failures)
    check(len(r["requests"]) >= 2, "回退后没有第二次请求", failures)
    check(not r["requests"][1].get("tools"), "回退后的请求仍带 tools", failures)
    check("回退成功" in "".join(r["outs"]), "回退后的最终答复缺失", failures)

    r = run_case("json_mode", "json_mode", "JSON 回归", mode="json")
    cases.append(r)
    print("[json_mode] requests=%d" % len(r["requests"]))
    check(r["error"] is None, "json 抛异常", failures)
    check(not r["requests"][0].get("tools"), "JSON 模式不应携带 tools", failures)
    check(os.path.exists(os.path.join(r["tmp"], "json.txt")), "JSON 模式工具未执行", failures)
    check("JSON完成" in "".join(r["outs"]), "JSON 模式最终答复缺失", failures)

    r = run_case("no_stream_options", "no_stream_options", "降级重试")
    cases.append(r)
    print("[no_stream_options] requests=%d" % len(r["requests"]))
    check(r["error"] is None, "no_stream_options 抛异常", failures)
    check(len(r["requests"]) >= 2, "未触发降级重试", failures)
    check("stream_options" not in (r["requests"][1] or {}), "降级请求仍带 stream_options", failures)
    check(bool(r["requests"][1].get("tools")), "降级后丢失 tools", failures)
    check("忽略 stream_options 成功" in "".join(r["outs"]), "降级后未完成", failures)

    r = run_case("midway_unsupported", "midway_unsupported", "中途回退")
    cases.append(r)
    print("[midway_unsupported] requests=%d" % len(r["requests"]))
    check(r["error"] is None, "midway 抛异常", failures)
    check(os.path.exists(os.path.join(r["tmp"], "mid.txt")), "回退前工具未执行", failures)
    check(len(r["requests"]) >= 3, "中途回退请求数不足", failures)
    check(not bool(r["requests"][-1].get("tools")), "回退后的请求仍带 tools", failures)
    check("中途回退成功" in "".join(r["outs"]), "中途回退最终答复缺失", failures)

    sub = run_subagent_case()
    print("[subagent] result=%s tools=%d" % (str(sub["result"])[:40], len(sub["requests"][0].get("tools", []) if sub["requests"] else [])))
    check(sub["error"] is None, "subagent 抛异常: %s" % sub["error"], failures)
    check(sub["result"].startswith("SUCCESS:"), "子 Agent 未返回 SUCCESS", failures)
    check("侦察报告" in sub["result"], "子 Agent 最终报告缺失", failures)
    if sub["requests"]:
        names = [s["function"]["name"] for s in sub["requests"][0].get("tools", [])]
        check("write_file" not in names, "侦察兵不应拿到 write_file", failures)
        check("read_file" in names or "list_directory" in names, "侦察兵工具集异常", failures)

    r = run_case("native_todo", "native_todo", "清单测试")
    cases.append(r)
    print("[native_todo] requests=%d todo=%s" % (len(r["requests"]), r["agent"]._todo_list))
    check(r["error"] is None, "todo 抛异常", failures)
    check(len(r["requests"]) >= 4, "未完成清单未被拦截（请求数 %d）" % len(r["requests"]), failures)
    check(all(t["status"] == "done" for t in r["agent"]._todo_list), "清单未全部完成", failures)

    for c in cases:
        shutil.rmtree(c["tmp"], ignore_errors=True)

    print("\n===== 结果 =====")
    if failures:
        print("FAIL (%d)" % len(failures))
        for f in failures:
            print(" - " + f)
        return 1
    print("PASS 全部用例通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
