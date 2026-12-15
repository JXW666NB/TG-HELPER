# -*- coding: utf-8 -*-
"""
TG Helper - 电商购物引擎（持久化登录态 + 搜索比价 + 自动加购物车）

设计要点：
- 持久化浏览器 Profile（launch_persistent_context），首次登录一次，后续自动携带登录态
- 京东/淘宝用桌面版上下文；拼多多用移动版上下文（PDD 网页购物车仅移动版可用）
- 所有 Playwright 操作在单一后台工作线程中串行执行（Playwright sync API 线程绑定，
  多线程并发会报 "cannot switch to a different thread"）
- 外部调用只投递任务并等待结果，自带超时保护
- 每个平台独立 Profile 目录，互不干扰
"""
import os
import re
import queue
import random
import threading
import time
from datetime import datetime

# ---------------- 平台配置 ----------------

DESKTOP_UA = (
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36"
)
MOBILE_UA = (
    "Mozilla/5.0 (iPhone; CPU iPhone OS 17_5 like Mac OS X) AppleWebKit/605.1.15 "
    "(KHTML, like Gecko) Version/17.5 Mobile/15E148 Safari/604.1"
)

LOGIN_URLS = {
    "jd": "https://passport.jd.com/new/login.aspx",
    "taobao": "https://login.taobao.com/member/login.jhtml",
    "pdd": "https://mobile.yangkeduo.com/login.html",
}

SEARCH_URLS = {
    "jd": "https://search.jd.com/Search?keyword={kw}&enc=utf-8",
    "taobao": "https://s.taobao.com/search?q={kw}",
    "pdd": "https://mobile.yangkeduo.com/search_result.html?search_key={kw}",
}

# 判定已登录的关键 Cookie 关键字（存在即视为已登录）
LOGIN_COOKIE_KEYS = {
    "jd": ("pt_key", "pt_pin"),
    "taobao": ("unb", "cookie2", "_tb_token_"),
    "pdd": ("PDDAccessToken", "pdd_user_id"),
}

PLATFORM_NAMES = {
    "jd": "京东",
    "taobao": "淘宝",
    "pdd": "拼多多",
}

# 平台默认值校验
_PLATFORMS = tuple(PLATFORM_NAMES.keys())


def _norm_platform(platform):
    """统一平台名：jd/taobao/pdd，支持中文别名"""
    if platform is None:
        return None
    p = str(platform).strip().lower()
    alias = {
        "jd": "jd", "jingdong": "jd", "京东": "jd",
        "tb": "taobao", "tao bao": "taobao", "淘宝": "taobao",
        "pdd": "pdd", "pinduoduo": "pdd", "拼多多": "pdd", "拼夕夕": "pdd",
    }
    return alias.get(p)


def _rand_delay(a=0.6, b=1.8):
    time.sleep(random.uniform(a, b))


class ShopEngine:
    """电商购物引擎（单例，工作线程串行执行所有 Playwright 操作）"""

    def __init__(self, base_dir="./shop_browser"):
        self.base_dir = base_dir
        os.makedirs(self.base_dir, exist_ok=True)
        # 以下对象只在工作线程内访问
        self._pw = None              # playwright 实例
        self._ctx = {}               # platform -> persistent context
        self._login_pages = {}       # platform -> 已打开的登录页
        self._queue = queue.Queue()
        self._worker = threading.Thread(target=self._run, daemon=True, name="shop-engine")
        self._worker.start()

    # ==================== 工作线程 ====================

    def _run(self):
        while True:
            item = self._queue.get()
            if item is None:
                break
            fn, result_q = item
            try:
                result = fn()
            except Exception as e:
                result = f"ERROR: 购物引擎内部异常: {type(e).__name__}: {e}"
            result_q.put(result)

    def _call(self, fn, timeout=240):
        """投递任务到工作线程并等待结果（超时保护）"""
        result_q = queue.Queue()
        self._queue.put((fn, result_q))
        try:
            return result_q.get(timeout=timeout)
        except queue.Empty:
            return "ERROR: 购物操作超时（%.0f 秒未返回），可能网络慢或页面卡死，请重试" % timeout

    # ==================== 上下文管理（工作线程内） ====================

    def _get_context(self, platform):
        """获取/创建某平台的持久化上下文"""
        if platform in self._ctx and self._ctx[platform] is not None:
            return self._ctx[platform], None
        try:
            from playwright.sync_api import sync_playwright
        except ImportError:
            return None, "ERROR: Playwright 未安装。请在电脑端执行：pip install playwright 且 playwright install chromium"

        profile_dir = os.path.join(self.base_dir, "profile_" + platform)
        os.makedirs(profile_dir, exist_ok=True)
        args = [
            "--no-sandbox",
            "--disable-setuid-sandbox",
            "--disable-blink-features=AutomationControlled",
            "--disable-features=IsolateOrigins,site-per-process",
            "--disable-infobars",
        ]
        try:
            self._pw = self._pw or sync_playwright().start()
            if platform == "pdd":
                ctx = self._pw.chromium.launch_persistent_context(
                    profile_dir,
                    headless=False,
                    args=args,
                    user_agent=MOBILE_UA,
                    viewport={"width": 390, "height": 844},
                    device_scale_factor=2,
                    is_mobile=True,
                    has_touch=True,
                    locale="zh-CN",
                )
            else:
                ctx = self._pw.chromium.launch_persistent_context(
                    profile_dir,
                    headless=False,
                    args=args,
                    user_agent=DESKTOP_UA,
                    viewport={"width": 1366, "height": 900},
                    locale="zh-CN",
                )
            ctx.add_init_script(
                "Object.defineProperty(navigator, 'webdriver', {get: () => undefined})"
            )
            self._ctx[platform] = ctx
            return ctx, None
        except Exception as e:
            return None, f"ERROR: 启动电商浏览器({PLATFORM_NAMES[platform]})失败: {e}"

    def _close_context(self, platform):
        """关闭平台上下文（持久化登录 Cookie 到磁盘）"""
        ctx = self._ctx.pop(platform, None)
        if ctx is not None:
            try:
                ctx.close()
            except Exception:
                pass
        self._login_pages.pop(platform, None)

    def _new_page(self, platform, url=None):
        """在工作线程内新建页面并（可选）导航"""
        ctx, err = self._get_context(platform)
        if err:
            return None, err
        page = ctx.new_page()
        if url:
            page.goto(url, wait_until="domcontentloaded", timeout=60000)
        return page, None

    def _snapshot(self, page, name):
        """失败诊断截图"""
        dbg = os.path.join(self.base_dir, "debug")
        os.makedirs(dbg, exist_ok=True)
        path = os.path.join(dbg, f"{name}_{datetime.now().strftime('%Y%m%d_%H%M%S')}.png")
        try:
            page.screenshot(path=path, full_page=False)
            return path
        except Exception:
            return None

    # ==================== 登录态管理 ====================

    def _do_login_status(self, platform=None):
        """检查指定平台（或全部）登录状态"""
        targets = [platform] if platform else list(PLATFORM_NAMES.keys())
        lines = []
        for p in targets:
            if p not in PLATFORM_NAMES:
                lines.append(f"- 未知平台「{platform}」，支持: jd/taobao/pdd")
                continue
            ctx, err = self._get_context(p)
            if err:
                lines.append(f"- {PLATFORM_NAMES[p]}: {err}")
                continue
            cookies = []
            try:
                cookies = ctx.cookies()
            except Exception as e:
                lines.append(f"- {PLATFORM_NAMES[p]}: 读取 Cookie 失败: {e}")
                continue
            keys = LOGIN_COOKIE_KEYS[p]
            found = [c for c in cookies if c.get("name") in keys]
            logged = len(found) >= 1 and any((c.get("value") or "") for c in found)
            state = "已登录" if logged else "未登录"
            detail = ""
            if logged:
                # 已登录则关闭上下文，把登录态写入磁盘（下次启动免登录）
                try:
                    self._close_context(p)
                    detail = "（登录态已保存到磁盘）"
                except Exception:
                    pass
            lines.append(f"- {PLATFORM_NAMES[p]}: {state}{detail}")
        return "SUCCESS: 电商登录状态：\n" + "\n".join(lines)

    def _do_open_login(self, platform):
        """在电脑打开登录页（QR 扫码/手机验证码登录），返回后用户自行登录"""
        if platform not in PLATFORM_NAMES:
            return f"ERROR: 未知平台「{platform}」，支持: jd/taobao/pdd"
        ctx, err = self._get_context(platform)
        if err:
            return err
        url = LOGIN_URLS[platform]
        try:
            # 复用已打开的登录页，避免重复开窗
            page = self._login_pages.get(platform)
            if page is None or page.is_closed():
                page = ctx.new_page()
                self._login_pages[platform] = page
            page.goto(url, wait_until="domcontentloaded", timeout=60000)
            page.bring_to_front()
        except Exception as e:
            return f"ERROR: 打开{PLATFORM_NAMES[platform]}登录页失败: {e}"
        tip = "登录完成后会保持登录状态，下次自动识别。\n"
        if platform == "jd":
            tip += "建议：在登录页选择「扫码登录」，用京东 App 扫码。"
        elif platform == "taobao":
            tip += "建议：在登录页选择「扫码登录」，用淘宝/支付宝 App 扫码。"
        else:
            tip += "建议：在登录页输入手机号，用验证码登录。"
        return f"SUCCESS: 已在电脑打开{PLATFORM_NAMES[platform]}登录页，请完成登录。{tip}"

    # ==================== 搜索 ====================

    def _do_search(self, keyword, platform, max_items):
        """搜索指定平台商品，返回结构化文本"""
        if platform not in PLATFORM_NAMES:
            return f"ERROR: 未知平台「{platform}」，支持: jd/taobao/pdd"
        kw = str(keyword).strip()
        if not kw:
            return "ERROR: 缺少搜索关键词 keyword"
        max_items = max(1, min(int(max_items), 20))
        url = SEARCH_URLS[platform].format(kw=kw)

        # 先看登录态，未登录直接提示（避免白跑）
        ls = self._check_logged_in(platform)
        if ls is not None and not ls:
            # 未残留用户登录页时才关闭窗口，避免打断进行中的登录
            lp = self._login_pages.get(platform)
            if lp is None or lp.is_closed():
                self._close_context(platform)
            return (
                f"ERROR: {PLATFORM_NAMES[platform]}未登录，无法搜索。"
                f"请先让用户在电脑执行「打开{PLATFORM_NAMES[platform]}登录」并完成一次登录，"
                f"或先用 shop_open_login 打开登录页。"
            )

        page, err = self._new_page(platform, url)
        if err:
            return err
        try:
            try:
                page.wait_for_load_state("networkidle", timeout=30000)
            except Exception:
                pass
            # 京东搜索页懒加载：先等待列表容器，滚动几次促使渲染
            if platform == "jd":
                try:
                    page.wait_for_selector("#J_goodsList", timeout=20000)
                    for _ in range(3):
                        page.mouse.wheel(0, 1500)
                        _rand_delay(0.5, 1.0)
                except Exception:
                    pass
            elif platform == "taobao":
                try:
                    page.wait_for_selector("#mainsrp-itemlist .items .item", timeout=25000)
                except Exception:
                    pass
            elif platform == "pdd":
                try:
                    page.wait_for_selector(".goods-list, .goods-item, [class*=goods-item], .item-card", timeout=25000)
                except Exception:
                    pass
            _rand_delay(1.0, 2.5)
            items, raw_text = self._extract_items(platform, page, max_items)
            if not items:
                shot = self._snapshot(page, f"search_{platform}_empty")
                extra = f"\n诊断截图: {shot}" if shot else ""
                hint = self._hint_for(platform)
                return (
                    f"INFO: {PLATFORM_NAMES[platform]}搜索「{kw}」未提取到商品（可能页面结构变化/风控/需登录）。"
                    f"{hint}{extra}\n页面文本片段:\n{raw_text[:1500]}"
                )
            # 确认已登录且搜索成功 → 顺手关闭上下文持久化（若登录态不确定则保留，避免打断进行中的登录）
            if ls is True:
                self._close_context(platform)
            return self._format_items(platform, kw, items)
        except Exception as e:
            shot = self._snapshot(page, f"search_{platform}_err")
            return f"ERROR: {PLATFORM_NAMES[platform]}搜索异常: {e}" + (f"\n诊断截图: {shot}" if shot else "")
        finally:
            try:
                page.close()
            except Exception:
                pass

    def _extract_items(self, platform, page, max_items):
        """按平台提取搜索结果；返回 (items, page_text)"""
        try:
            if platform == "jd":
                script = """
                (() => {
                  const out = [];
                  document.querySelectorAll('#J_goodsList li.gl-item').forEach(li => {
                    const sku = li.getAttribute('data-sku') || '';
                    const a = li.querySelector('.p-name a, .p-img a');
                    const title = (a ? (a.getAttribute('title') || a.innerText || '') : '')
                        .replace(/\\s+/g, ' ').trim();
                    const price = (li.querySelector('.p-price i') || {}).innerText || '';
                    const shop = (li.querySelector('.p-shop a') || {}).innerText || '';
                    const href = (li.querySelector('.p-img a') || {}).getAttribute('href') || '';
                    const url = href.startsWith('//') ? 'https:' + href : (href.startsWith('http') ? href : '');
                    out.push({id: sku, title, price, shop, url, platform: 'jd'});
                  });
                  return out;
                })()
                """
            elif platform == "taobao":
                script = """
                (() => {
                  const out = [];
                  document.querySelectorAll('#mainsrp-itemlist .items .item[data-category="auctions"]').forEach(el => {
                    const nid = el.getAttribute('data-nid') || '';
                    const title = (el.querySelector('.title') || {}).innerText
                        ?.replace(/\\s+/g, ' ').trim() || '';
                    const price = (el.querySelector('.price strong') || {}).innerText || '';
                    const shop = (el.querySelector('.shop .shopname, .shopname') || {}).innerText || '';
                    out.push({id: nid, title, price, shop,
                              url: nid ? 'https://item.taobao.com/item.htm?id=' + nid : '', platform: 'taobao'});
                  });
                  return out;
                })()
                """
            else:  # pdd 移动版
                script = """
                (() => {
                  const out = [];
                  const seen = new Set();
                  document.querySelectorAll('a[href*="goods.html"], [class*="goods-item"], [class*="goods-card"], [class*="item-card"]').forEach(el => {
                    const link = el.closest('a') || el;
                    let href = link.getAttribute('href') || '';
                    if (!href.includes('goods_id') && !href.includes('goods.html')) {
                      const inner = link.querySelector('a[href*="goods"]');
                      if (inner) { link = inner; href = inner.getAttribute('href') || ''; }
                    }
                    const m = href.match(/goods_id=(\\d+)/);
                    const id = m ? m[1] : '';
                    if (!id || seen.has(id)) return;
                    seen.add(id);
                    const title = (link.querySelector('[class*="goods-name"], [class*="title"], [class*="name"]') || {}).innerText
                        ?.replace(/\\s+/g, ' ').trim() || '';
                    const price = (link.querySelector('[class*="price"], [class*="money"]') || {}).innerText
                        ?.replace(/[^0-9.]+/g, '').trim() || '';
                    const url = href.startsWith('//') ? 'https:' + href : (href.startsWith('http') ? href : 'https://mobile.yangkeduo.com' + href);
                    out.push({id, title, price, shop: '', url, platform: 'pdd'});
                  });
                  return out;
                })()
                """
            items = page.evaluate(script) or []
            items = [i for i in items if (i.get("title") or i.get("id"))]
            items = items[:max_items]
        except Exception:
            items = []
        try:
            raw_text = page.evaluate("document.body ? document.body.innerText.slice(0, 6000) : ''")
        except Exception:
            raw_text = ""
        return items, raw_text

    def _hint_for(self, platform):
        if platform == "jd":
            return "提示：京东需登录且页面为懒加载，稍后重试；或让用户核对登录页是否成功。"
        if platform == "taobao":
            return "提示：淘宝风控严格，若弹出滑块验证/需登录，请人工验证一次后重试。"
        return "提示：拼多多移动版搜索需登录态，若跳转首页/登录页请人工登录一次后重试。"

    def _format_items(self, platform, kw, items):
        pname = PLATFORM_NAMES[platform]
        lines = [f"【{pname}搜索结果】关键词: {kw}（{len(items)}条）"]
        for idx, it in enumerate(items, 1):
            price = it.get("price") or "?"
            title = (it.get("title") or "")[:60]
            shop = it.get("shop") or ""
            lines.append(f"{idx}. ¥{price} | {title} | {shop} | {it.get('url', '')}")
        if platform == "jd" or platform == "taobao" or platform == "pdd":
            lines.append(f"加购方法: shop_add_cart(url=商品链接) 即可把该商品加入{pname}购物车")
        return "SUCCESS: " + "\n".join(lines)

    # ==================== 加购物车 ====================

    def _do_add_cart(self, url, count, platform=None):
        """把商品加入购物车（支持 URL 或商品ID）"""
        if not url or not str(url).strip():
            return "ERROR: 缺少商品 url（商品链接或ID）"
        target = str(url).strip()
        count = max(1, int(count or 1))

        # 自动识别平台
        p = platform
        if p is None:
            if "jd.com" in target or target.isdigit():
                p = "jd"
            elif "taobao.com" in target or "tmall.com" in target or "item.htm?id" in target:
                p = "taobao"
            elif "yangkeduo.com" in target or "pinduoduo.com" in target or "goods_id" in target:
                p = "pdd"
        p = _norm_platform(p)
        if not p:
            return "ERROR: 无法识别平台，请在 url 中包含平台域名或显式传 platform=jd/taobao/pdd"

        ls = self._check_logged_in(p)
        if ls is not None and not ls:
            # 未残留用户登录页时才关闭窗口，避免打断进行中的登录
            lp = self._login_pages.get(p)
            if lp is None or lp.is_closed():
                self._close_context(p)
            return (
                f"ERROR: {PLATFORM_NAMES[p]}未登录，无法加购。"
                f"请先在电脑完成一次{PLATFORM_NAMES[p]}登录（shop_open_login）。"
            )

        try:
            if p == "jd":
                return self._add_cart_jd(target, count)
            if p == "taobao":
                return self._add_cart_taobao(target, count)
            return self._add_cart_pdd(target, count)
        except Exception as e:
            return f"ERROR: 加购失败: {e}"

    def _add_cart_jd(self, target, count):
        """京东加购：走官方 gate.action 接口（登录态下最稳定）"""
        sku = re.search(r"(?:sku|ware|pid)[=/]?(\d{6,})|(\d{6,})", target)
        if not sku:
            return "ERROR: 京东商品链接无法解析出 SKU ID"
        pid = sku.group(1) or sku.group(2)
        ctx, err = self._get_context("jd")
        if err:
            return err
        page, err = self._new_page("jd")
        if err:
            return err
        try:
            page.goto(f"https://cart.jd.com/gate.action?pid={pid}&pcount={count}&ptype=1",
                      wait_until="domcontentloaded", timeout=60000)
            _rand_delay(1.5, 2.5)
            text = page.evaluate("document.body ? document.body.innerText.slice(0, 2000) : ''")
            self._close_context("jd")  # 持久化
            # 验证：打开购物车页确认该 SKU 存在
            ok, cart_text = self._verify_jd_cart(pid)
            if ok:
                return f"SUCCESS: 已把京东商品({pid}) x{count} 加入购物车，并在购物车中确认到该商品。"
            if "成功" in text or "请先登录" not in text:
                return f"SUCCESS: 京东加购请求已提交（SKU {pid} x{count}）。建议执行 shop_cart 复核。\n返回: {text[:300]}"
            return f"ERROR: 京东加购失败，请检查登录态。返回: {text[:300]}"
        finally:
            try:
                page.close()
            except Exception:
                pass

    def _verify_jd_cart(self, pid):
        """打开京东购物车页验证 SKU 是否已加入"""
        try:
            page, err = self._new_page("jd", "https://cart.jd.com/cart.action")
            if err:
                return False, err
            try:
                page.wait_for_load_state("networkidle", timeout=20000)
            except Exception:
                pass
            text = page.evaluate("document.body ? document.body.innerText : ''") or ""
            page.close()
            return (pid in text), text[:300]
        except Exception:
            return False, ""

    def _add_cart_taobao(self, target, count):
        """淘宝加购：打开商品详情页，点击「加入购物车」按钮"""
        m = re.search(r"id[=/](\d+)", target)
        nid = m.group(1) if m else (target if target.isdigit() else None)
        if not nid:
            return "ERROR: 淘宝商品链接无法解析出商品ID"
        item_url = f"https://item.taobao.com/item.htm?id={nid}"
        page, err = self._new_page("taobao", item_url)
        if err:
            return err
        shot = None
        try:
            try:
                page.wait_for_load_state("networkidle", timeout=30000)
            except Exception:
                pass
            # 若出现规格选择弹层，先关闭或选择默认规格
            try:
                page.wait_for_selector("#J_LinkBasket, .tb-btn-basket, button[class*=basket], a[class*=basket]", timeout=20000)
            except Exception:
                pass
            # 尝试点击「加入购物车」
            clicked = False
            for sel in ["#J_LinkBasket", ".tb-btn-basket", "button.add-cart", "a[class*=add-cart]", "#J_LinkBasket"]:
                try:
                    btn = page.query_selector(sel)
                    if btn:
                        btn.click(timeout=8000)
                        clicked = True
                        break
                except Exception:
                    continue
            if not clicked:
                # 文本兜底
                try:
                    page.click("text=加入购物车", timeout=8000)
                    clicked = True
                except Exception:
                    pass
            _rand_delay(1.5, 3.0)
            if clicked:
                # 可能弹出规格选择，点第一个可选项
                try:
                    page.wait_for_selector("text=加入购物车", timeout=5000)
                    page.click("text=加入购物车", timeout=5000)
                except Exception:
                    pass
                self._close_context("taobao")
                return f"SUCCESS: 已点击淘宝商品({nid})「加入购物车」。\n提示: 若商品有规格/颜色选项，请在电脑浏览器中确认已选规格；执行 shop_cart 可复核。"
            shot = self._snapshot(page, "taobao_addcart")
            return f"ERROR: 未找到淘宝「加入购物车」按钮（可能需登录/页面结构变化）。" + (f"\n诊断截图: {shot}" if shot else "")
        except Exception as e:
            shot = shot or self._snapshot(page, "taobao_addcart_err")
            return f"ERROR: 淘宝加购异常: {e}" + (f"\n诊断截图: {shot}" if shot else "")
        finally:
            try:
                page.close()
            except Exception:
                pass

    def _add_cart_pdd(self, target, count):
        """拼多多加购：打开商品详情页，点击「加入购物车」"""
        m = re.search(r"goods_id[=/](\d+)", target)
        gid = m.group(1) if m else (target if target.isdigit() else None)
        if not gid:
            return "ERROR: 拼多多商品链接无法解析出 goods_id"
        item_url = f"https://mobile.yangkeduo.com/goods.html?goods_id={gid}"
        page, err = self._new_page("pdd", item_url)
        if err:
            return err
        shot = None
        try:
            try:
                page.wait_for_load_state("networkidle", timeout=30000)
            except Exception:
                pass
            try:
                page.wait_for_selector("text=加入购物车", timeout=20000)
            except Exception:
                pass
            clicked = False
            try:
                page.click("text=加入购物车", timeout=8000)
                clicked = True
            except Exception:
                pass
            if not clicked:
                for sel in ["[class*=cart-btn]", "button:has-text('加入购物车')", "div:has-text('加入购物车')"]:
                    try:
                        page.click(sel, timeout=6000)
                        clicked = True
                        break
                    except Exception:
                        continue
            _rand_delay(1.5, 3.0)
            if clicked:
                self._close_context("pdd")
                return f"SUCCESS: 已点击拼多多商品({gid})「加入购物车」。\n提示: 拼多多加购成功后自动持久化登录态，执行 shop_cart 可复核。"
            shot = self._snapshot(page, "pdd_addcart")
            return f"ERROR: 未找到拼多多「加入购物车」按钮（可能需登录/页面结构变化）。" + (f"\n诊断截图: {shot}" if shot else "")
        except Exception as e:
            shot = shot or self._snapshot(page, "pdd_addcart_err")
            return f"ERROR: 拼多多加购异常: {e}" + (f"\n诊断截图: {shot}" if shot else "")
        finally:
            try:
                page.close()
            except Exception:
                pass

    # ==================== 购物车查看 ====================

    def _do_cart(self, platform):
        """查看指定平台购物车内容"""
        if platform not in PLATFORM_NAMES:
            return f"ERROR: 未知平台「{platform}」，支持: jd/taobao/pdd"
        ls = self._check_logged_in(platform)
        if ls is not None and not ls:
            return f"ERROR: {PLATFORM_NAMES[platform]}未登录，无法查看购物车。"
        try:
            if platform == "jd":
                return self._cart_jd()
            if platform == "taobao":
                return self._cart_taobao()
            return self._cart_pdd()
        except Exception as e:
            return f"ERROR: 查看{PLATFORM_NAMES[platform]}购物车失败: {e}"

    def _cart_jd(self):
        page, err = self._new_page("jd", "https://cart.jd.com/cart.action")
        if err:
            return err
        try:
            try:
                page.wait_for_load_state("networkidle", timeout=25000)
            except Exception:
                pass
            data = page.evaluate("""
            (() => {
              const out = [];
              document.querySelectorAll('.item-goods, .cart-item, .item-list .item').forEach(el => {
                const title = (el.querySelector('.p-name, .goods-name, [class*=name]') || {}).innerText
                    ?.replace(/\\s+/g, ' ').trim() || '';
                const price = (el.querySelector('.p-price, [class*=price]') || {}).innerText || '';
                const count = (el.querySelector('.p-quantity, [class*=quantity], [class*=num]') || {}).innerText || '';
                if (title) out.push({title: title.slice(0, 50), price, count});
              });
              const total = document.querySelector('.amount-sum, .price-sum, [class*=total]');
              return {items: out, total: total ? total.innerText.trim() : ''};
            })()
            """)
            items = data.get("items") or []
            if not items:
                text = page.evaluate("document.body ? document.body.innerText.slice(0, 1200) : ''")
                return f"INFO: 京东购物车未解析到商品（可能为空车）。页面文本: {text[:500]}"
            lines = [f"【京东购物车】共{len(items)}件"]
            for i, it in enumerate(items, 1):
                lines.append(f"{i}. {it['title']} | ¥{it.get('price','')} | 数量:{it.get('count','')}")
            if data.get("total"):
                lines.append(f"合计: {data['total']}")
            return "SUCCESS: " + "\n".join(lines)
        finally:
            try:
                page.close()
            except Exception:
                pass

    def _cart_taobao(self):
        page, err = self._new_page("taobao", "https://cart.taobao.com/cart.htm")
        if err:
            return err
        try:
            try:
                page.wait_for_load_state("networkidle", timeout=25000)
            except Exception:
                pass
            data = page.evaluate("""
            (() => {
              const out = [];
              document.querySelectorAll('.cart-item, .item-info, [class*=cart] [class*=item]').forEach(el => {
                const title = (el.querySelector('.item-title, .title, [class*=title]') || {}).innerText
                    ?.replace(/\\s+/g, ' ').trim() || '';
                const price = (el.querySelector('.item-price, .price, [class*=price]') || {}).innerText || '';
                if (title) out.push({title: title.slice(0, 50), price});
              });
              return out;
            })()
            """)
            items = data or []
            if not items:
                text = page.evaluate("document.body ? document.body.innerText.slice(0, 1200) : ''")
                return f"INFO: 淘宝购物车未解析到商品（可能为空车）。页面文本: {text[:500]}"
            lines = [f"【淘宝购物车】共{len(items)}件"]
            for i, it in enumerate(items, 1):
                lines.append(f"{i}. {it['title']} | ¥{it.get('price','')}")
            return "SUCCESS: " + "\n".join(lines)
        finally:
            try:
                page.close()
            except Exception:
                pass

    def _cart_pdd(self):
        page, err = self._new_page("pdd", "https://mobile.yangkeduo.com/cart.html")
        if err:
            return err
        try:
            try:
                page.wait_for_load_state("networkidle", timeout=25000)
            except Exception:
                pass
            data = page.evaluate("""
            (() => {
              const out = [];
              document.querySelectorAll('[class*=cart] [class*=goods], [class*=item], [class*=list] [class*=name]').forEach(el => {
                const title = (el.querySelector('[class*=name], [class*=title]') || el).innerText
                    ?.replace(/\\s+/g, ' ').trim() || '';
                const price = (el.querySelector('[class*=price], [class*=money]') || {}).innerText
                    ?.replace(/[^0-9.]+/g, '').trim() || '';
                if (title && title.length > 2) out.push({title: title.slice(0, 50), price});
              });
              return out;
            })()
            """)
            items = data or []
            if not items:
                text = page.evaluate("document.body ? document.body.innerText.slice(0, 1200) : ''")
                return f"INFO: 拼多多购物车未解析到商品（可能为空车）。页面文本: {text[:500]}"
            lines = [f"【拼多多购物车】共{len(items)}件"]
            for i, it in enumerate(items, 1):
                lines.append(f"{i}. {it['title']} | ¥{it.get('price','')}")
            return "SUCCESS: " + "\n".join(lines)
        finally:
            try:
                page.close()
            except Exception:
                pass

    # ==================== 比价 ====================

    def _do_compare(self, keyword, max_items):
        """三平台统一比价：返回合并、按价格排序结果"""
        kw = str(keyword).strip()
        if not kw:
            return "ERROR: 缺少比价关键词 keyword"
        max_items = max(1, min(int(max_items), 8))
        results = []      # (price_float, platform, item)
        notes = []
        for p in _PLATFORMS:
            ls = self._check_logged_in(p)
            if ls is not None and not ls:
                notes.append(f"{PLATFORM_NAMES[p]}: 未登录，跳过")
                # 未残留用户登录页时才关闭窗口
                lp = self._login_pages.get(p)
                if lp is None or lp.is_closed():
                    self._close_context(p)
                continue
            items, raw_text = self._search_raw(p, kw, max_items)
            if items:
                for it in items:
                    price = self._parse_price(it.get("price", ""))
                    if price is not None:
                        results.append((price, p, it))
            else:
                notes.append(f"{PLATFORM_NAMES[p]}: 未提取到结果{('（' + raw_text[:80] + '…）') if raw_text else ''}")
        if not results:
            return (
                "ERROR: 三平台均未获取到可比价商品。"
                + ("\n".join(notes) if notes else "")
                + "\n提示: 请先确保京东/淘宝/拼多多至少一个平台已在电脑完成登录（shop_open_login）。"
            )
        results.sort(key=lambda x: x[0])
        lines = [f"【全网比价】{kw}（按价格从低到高）"]
        for rank, (price, p, it) in enumerate(results, 1):
            title = (it.get("title") or "")[:50]
            shop = it.get("shop") or ""
            lines.append(
                f"{rank}. {PLATFORM_NAMES[p]} ¥{it.get('price','')} | {title} | {shop} | {it.get('url','')}"
            )
        lines.append(f"\n最便宜: {PLATFORM_NAMES[results[0][1]]} ¥{results[0][0]}")
        if notes:
            lines.append("未参与: " + "；".join(notes))
        return "SUCCESS: " + "\n".join(lines)

    def _search_raw(self, platform, kw, max_items):
        """返回 (items, raw_text)，不格式化"""
        url = SEARCH_URLS[platform].format(kw=kw)
        page, err = self._new_page(platform, url)
        if err:
            return [], err
        try:
            try:
                page.wait_for_load_state("networkidle", timeout=30000)
            except Exception:
                pass
            if platform == "jd":
                try:
                    page.wait_for_selector("#J_goodsList", timeout=20000)
                    for _ in range(2):
                        page.mouse.wheel(0, 1200)
                        _rand_delay(0.4, 0.8)
                except Exception:
                    pass
            elif platform == "taobao":
                try:
                    page.wait_for_selector("#mainsrp-itemlist .items .item", timeout=25000)
                except Exception:
                    pass
            else:
                try:
                    page.wait_for_selector(".goods-list, .goods-item, [class*=goods-item], .item-card", timeout=25000)
                except Exception:
                    pass
            _rand_delay(1.0, 2.0)
            items, raw_text = self._extract_items(platform, page, max_items)
            return items, raw_text
        finally:
            try:
                page.close()
            except Exception:
                pass

    @staticmethod
    def _parse_price(s):
        m = re.search(r"(\d+(?:\.\d+)?)", str(s or ""))
        return float(m.group(1)) if m else None

    # ==================== 诊断 ====================

    def _do_diag(self, platform):
        """输出平台诊断信息（页面标题/关键元素/Cookie 概览），供 AI 与用户排查"""
        if platform not in PLATFORM_NAMES:
            return f"ERROR: 未知平台「{platform}」，支持: jd/taobao/pdd"
        lines = [f"【{PLATFORM_NAMES[platform]}诊断】"]
        ctx, err = self._get_context(platform)
        if err:
            lines.append(err)
            return "INFO: " + "\n".join(lines)
        try:
            cookies = ctx.cookies()
            keys = {c.get("name") for c in cookies}
            lines.append(f"Cookie 数量: {len(cookies)}；关键Cookie: {[k for k in LOGIN_COOKIE_KEYS[platform] if k in keys]}")
        except Exception as e:
            lines.append(f"Cookie 读取失败: {e}")
        try:
            page, err = self._new_page(platform, LOGIN_URLS[platform])
            if err:
                lines.append(err)
            else:
                try:
                    page.wait_for_load_state("networkidle", timeout=20000)
                except Exception:
                    pass
                title = page.title()
                text = page.evaluate("document.body ? document.body.innerText.slice(0, 500) : ''")
                lines.append(f"页面标题: {title}")
                lines.append(f"页面文本: {text[:300]}")
                shot = self._snapshot(page, f"diag_{platform}")
                if shot:
                    lines.append(f"截图: {shot}")
                page.close()
        except Exception as e:
            lines.append(f"页面检查异常: {e}")
        return "INFO: " + "\n".join(lines)

    def _check_logged_in(self, platform):
        """快速判定登录态（工作线程内调用）；None 表示无法判定"""
        try:
            ctx, err = self._get_context(platform)
            if err:
                return None
            cookies = ctx.cookies()
            keys = LOGIN_COOKIE_KEYS[platform]
            found = [c for c in cookies if c.get("name") in keys]
            return len(found) >= 1 and any((c.get("value") or "") for c in found)
        except Exception:
            return None

    # ==================== 公开接口（线程安全） ====================

    def login_status(self, platform=None):
        return self._call(lambda: self._do_login_status(platform), timeout=120)

    def open_login(self, platform):
        return self._call(lambda: self._do_open_login(platform), timeout=90)

    def search(self, keyword, platform, max_items=8):
        return self._call(lambda: self._do_search(keyword, platform, max_items), timeout=180)

    def add_cart(self, url, count=1, platform=None):
        return self._call(lambda: self._do_add_cart(url, count, platform), timeout=180)

    def cart(self, platform):
        return self._call(lambda: self._do_cart(platform), timeout=120)

    def compare(self, keyword, max_items=5):
        return self._call(lambda: self._do_compare(keyword, max_items), timeout=400)

    def diag(self, platform):
        return self._call(lambda: self._do_diag(platform), timeout=120)

    def status(self):
        return self.login_status()

    def close(self):
        try:
            self._queue.put(None)
        except Exception:
            pass


# ==================== 模块级单例（跨 Tools 实例共享，避免 Profile 锁冲突） ====================

_engine = None


def get_shop_engine():
    global _engine
    if _engine is None:
        _engine = ShopEngine()
    return _engine
