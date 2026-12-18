#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 EJIT 进展汇报 PPT —— 浅色述职风格(文件名按当前日期动态命名)。"""
import math
import subprocess
import sys
from datetime import datetime
from pathlib import Path

from pptx import Presentation
from pptx.dml.color import RGBColor
from pptx.enum.shapes import MSO_SHAPE
from pptx.enum.text import MSO_ANCHOR, PP_ALIGN
from pptx.oxml import parse_xml
from pptx.oxml.ns import nsdecls, qn
from pptx.util import Inches, Pt

# ───────────────── 浅色配色: 白底, 蓝/青做强调, 深色只用于文字 ─────────────────
INK         = RGBColor(0x1B, 0x35, 0x57)   # 标题
BODY        = RGBColor(0x3D, 0x4B, 0x5C)   # 正文
MUTED       = RGBColor(0x7B, 0x87, 0x94)   # 次要文字
PRIMARY     = RGBColor(0x2F, 0x7F, 0xD6)   # 强调蓝
PRIM_DK     = RGBColor(0x23, 0x61, 0xA8)
PRIM_TINT   = RGBColor(0xE9, 0xF2, 0xFC)
PRIM_TINT2  = RGBColor(0xD3, 0xE6, 0xF8)
TEAL        = RGBColor(0x17, 0xA3, 0x97)
TEAL_DK     = RGBColor(0x0F, 0x7C, 0x73)
TEAL_TINT   = RGBColor(0xE3, 0xF6, 0xF3)
GREEN       = RGBColor(0x2E, 0x9E, 0x6B)
GREEN_TINT  = RGBColor(0xE6, 0xF5, 0xEC)
AMBER       = RGBColor(0xE0, 0x89, 0x1E)
AMBER_DK    = RGBColor(0xB5, 0x6A, 0x0C)
AMBER_TINT  = RGBColor(0xFF, 0xF3, 0xDF)
VIOLET      = RGBColor(0x7A, 0x6B, 0xD1)
VIOLET_TINT = RGBColor(0xEF, 0xEF, 0xFB)
BORDER      = RGBColor(0xDA, 0xE3, 0xEC)
ROW_ALT     = RGBColor(0xF7, 0xFA, 0xFD)
WHITE       = RGBColor(0xFF, 0xFF, 0xFF)

OK, PEND, TODO = "✓", "◐", "○"
ST_COLOR = {OK: GREEN, PEND: AMBER, TODO: MUTED}
ST_NAME = {OK: "已实现", PEND: "待板端验收"}

prs = Presentation()
prs.slide_width = Inches(13.333)
prs.slide_height = Inches(7.5)
BLANK = prs.slide_layouts[6]
FONT = "微软雅黑"
I = Inches
M = 0.42                 # 页边距(英寸)
CW = 13.333 - 2 * M      # 内容宽度
TODAY = datetime.now()
REPORT_DATE = f"{TODAY:%Y.%m.%d}"
PERIOD_START = "2026-09-16"   # 上一版汇报之后算"本期"

REPO_ROOT = Path(__file__).resolve().parents[1]
BASE_REF_CANDIDATES = ("release/21.x", "origin/release/21.x")
# GitHub 已合并 PR 数(2026-12-18 查询); squash 合并的提交在本地仓库看不到
MERGED_PRS = 169
MERGED_PRS_THIS_PERIOD = 20
PREV_ADDED_K = 96.9     # 上一版(20260916)的数字
PREV_DOCS = 30
NO_STYLE = "{2D5ABB26-0587-4C30-8999-92F81FD0307C}"


def git(*args):
    return subprocess.check_output(["git", *args], cwd=REPO_ROOT, text=True)


def resolve_base_ref():
    for ref in BASE_REF_CANDIDATES:
        try:
            subprocess.check_output(["git", "rev-parse", "--verify", ref], cwd=REPO_ROOT,
                                    stderr=subprocess.DEVNULL)
            return ref
        except subprocess.CalledProcessError:
            pass
    return BASE_REF_CANDIDATES[0]


def count_ejit_commits(since=None):
    """全分支按(作者日期, 标题)去重的 [EJIT] 提交数。"""
    args = ["log", "--all"] + (["--since=" + since] if since else [])
    lines = git(*args, "--grep=\\[EJIT\\]", "--format=%ad %s", "--date=iso")
    return len(set(lines.splitlines()))


def collect_work_stats():
    """当前分支相对 release/21.x 的全量增量; 无共同祖先时退回两棵树直接对比。"""
    base = resolve_base_ref()
    has_base = subprocess.run(["git", "merge-base", base, "HEAD"], cwd=REPO_ROOT,
                              capture_output=True).returncode == 0
    rng = [f"{base}...HEAD"] if has_base else [base, "HEAD"]
    stats = {"added": 0, "code": 0, "test": 0, "docs": 0}
    src = {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".inc", ".td", ".def", ".cmake",
           ".py", ".sh", ".ld", ".ll"}
    for line in git("diff", "--numstat", *rng, "--", ".",
                    ":(exclude)jit_design_doc/*.pptx").splitlines():
        added_s, _, path = line.split("\t")[:3]
        if added_s == "-":
            continue
        added, path = int(added_s), path.replace("\\", "/")
        is_test = path.startswith("ejit_test/") or "/test/" in path or "/unittests/" in path
        is_code = Path(path).suffix in src or path.endswith("CMakeLists.txt")
        stats["added"] += added
        if is_code or (is_test and not path.endswith("README.md")):
            stats["code"] += added
        if is_test:
            stats["test"] += added
    names = git("diff", "--name-only", *rng, "--", "jit_design_doc",
                ":(exclude)jit_design_doc/*.pptx").splitlines()
    stats["docs"] = sum(p.endswith(".md") for p in names)
    return stats


def fmt_k(n):
    return f"{n / 1000:.1f}K" if n >= 10000 else f"{n:,}"


# ───────────────── 绘图辅助 ─────────────────
OVERFLOW = []


def est_w(text, pt):
    """估算文本宽度(英寸): 汉字 1em, 大写/数字 0.62em, 其余拉丁 0.53em。"""
    em = 0.0
    for ch in text:
        if ord(ch) >= 0x2E80 or ch in "✓◐★→×○":
            em += 1.0
        elif ch == " ":
            em += 0.32
        elif ch.isupper() or ch.isdigit():
            em += 0.62
        else:
            em += 0.53
    return em * pt / 72.0


def set_ea(run):
    run._r.get_or_add_rPr().find(qn("a:latin")).addnext(
        parse_xml(f'<a:ea {nsdecls("a")} typeface="{FONT}"/>'))


def slide():
    return prs.slides.add_slide(BLANK)


def _finish(sp, fill, line, line_w):
    style = sp._element.find(qn("p:style"))
    if style is not None:
        sp._element.remove(style)
    sp.fill.solid()
    sp.fill.fore_color.rgb = fill
    if line is None:
        sp.line.fill.background()
    else:
        sp.line.color.rgb = line
        sp.line.width = Pt(line_w)
    sp.shadow.inherit = False
    return sp


def rect(s, x, y, w, h, fill, line=None, line_w=0.75):
    return _finish(s.shapes.add_shape(MSO_SHAPE.RECTANGLE, I(x), I(y), I(w), I(h)), fill, line, line_w)


def rrect(s, x, y, w, h, fill, line=None, line_w=0.75, radius=0.3):
    sp = s.shapes.add_shape(MSO_SHAPE.ROUNDED_RECTANGLE, I(x), I(y), I(w), I(h))
    sp.adjustments[0] = radius
    return _finish(sp, fill, line, line_w)


def oval(s, x, y, d, fill, line=None, line_w=1.0):
    return _finish(s.shapes.add_shape(MSO_SHAPE.OVAL, I(x), I(y), I(d), I(d)), fill, line, line_w)


def txt(s, x, y, w, h, paras, align=PP_ALIGN.LEFT, anchor=MSO_ANCHOR.TOP, check=False, inset=0.03):
    """paras: 段落列表, 每段是 (文本, 字号, 颜色, 粗体) 的列表。check=True 查单行宽度, 'multi' 查高度。"""
    tb = s.shapes.add_textbox(I(x), I(y), I(w), I(h))
    tf = tb.text_frame
    tf.word_wrap = True
    tf.vertical_anchor = anchor
    tf.margin_left = tf.margin_right = I(inset)
    tf.margin_top = tf.margin_bottom = I(0.01)
    for i, para in enumerate(paras):
        p = tf.paragraphs[0] if i == 0 else tf.add_paragraph()
        p.alignment = align
        for (t, sz, col, bold) in para:
            r = p.add_run()
            r.text = t
            r.font.size = Pt(sz)
            r.font.bold = bold
            r.font.color.rgb = col
            r.font.name = FONT
            set_ea(r)
    if check:
        lines, max_pt = 0, 0
        for para in paras:
            width = sum(est_w(t, sz) for (t, sz, _, _) in para)
            lines += max(1, math.ceil(width / max(w - 2 * inset, 0.1)))
            max_pt = max(max_pt, *(sz for (_, sz, _, _) in para))
            if check is True and width > w - 2 * inset:
                OVERFLOW.append(f"宽 {width:.2f} > {w - 2 * inset:.2f}in: {''.join(t for (t, _, _, _) in para)}")
        if lines * max_pt * 1.3 / 72 > h:
            OVERFLOW.append(f"高 {lines} 行 > {h:.2f}in: {''.join(t for (t, _, _, _) in paras[0])[:40]}")
    return tb


def header(s, title, subtitle):
    rect(s, M, 0.26, 0.075, 0.66, PRIMARY)
    txt(s, M + 0.17, 0.2, CW - 0.17, 0.46, [[(title, 22, INK, True)]],
        anchor=MSO_ANCHOR.MIDDLE, check=True)
    txt(s, M + 0.18, 0.65, CW - 0.18, 0.28, [[(subtitle, 10.5, MUTED, False)]],
        anchor=MSO_ANCHOR.MIDDLE, check=True)
    rect(s, M, 1.0, CW, 0.012, BORDER)


def footer(s, page):
    txt(s, M, 7.12, 8.0, 0.24, [[(f"EmbeddedJIT 进展汇报 · {REPORT_DATE}", 8, MUTED, False)]])
    txt(s, 13.333 - M - 1.2, 7.12, 1.2, 0.24, [[(str(page), 9, MUTED, True)]], align=PP_ALIGN.RIGHT)


def card(s, x, y, w, h, bar=PRIMARY, fill=WHITE):
    rect(s, x, y, w, h, fill, line=BORDER, line_w=0.6)
    rect(s, x, y, 0.055, h, bar)


def runs_w(runs, pad):
    return sum(est_w(t, sz) for (t, sz, _, _) in runs) + 2 * pad


def chip(s, x, y, runs, fill=WHITE, line=BORDER, h=0.26, pad=0.1):
    w = runs_w(runs, pad)
    rrect(s, x, y, w, h, fill, line, 0.6, 0.5)
    txt(s, x, y, w, h, [runs], align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE, inset=0)
    return w


def flow(s, x, y, avail, groups, label_w=0.0, gap=0.08, pitch=0.31, **kw):
    """把若干 chip 从左到右排满换行; 返回占用行数。"""
    cx, rows = label_w, 1
    for runs in groups:
        w = runs_w(runs, kw.get("pad", 0.1))
        if cx > label_w and cx + w > avail:
            cx, rows, y = label_w, rows + 1, y + pitch
        chip(s, x + cx, y, runs, **kw)
        cx += w + gap
    return rows


def tile(s, x, y, w, h, value, label):
    rect(s, x, y, w, h, ROW_ALT, line=BORDER, line_w=0.5)
    txt(s, x + 0.12, y + 0.02, w - 0.2, 0.18, [[(label, 8, MUTED, False)]], anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
    txt(s, x + 0.12, y + 0.19, w - 0.2, h - 0.21, [[(value, 13, PRIM_DK, True)]], anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)


def pill(s, x, y, runs, fill, h=0.28, pad=0.12):
    return chip(s, x, y, runs, fill=fill, line=None, h=h, pad=pad)


def set_border(cell, side, color, w_pt):
    tcPr = cell._tc.get_or_add_tcPr()
    old = tcPr.find(qn("a:ln" + side))
    if old is not None:
        tcPr.remove(old)
    ln = parse_xml(
        f'<a:ln{side} {nsdecls("a")} w="{int(w_pt * 12700)}" cap="flat" cmpd="sng" algn="ctr">'
        f'<a:solidFill><a:srgbClr val="{color}"/></a:solidFill></a:ln{side}>')
    tcPr.insert("LRTB".index(side), ln)


def fill_cell(cell, runs, fill, align, avail, borders=()):
    for (side, color, w) in borders:
        set_border(cell, side, color, w)
    cell.fill.solid()
    cell.fill.fore_color.rgb = fill
    cell.vertical_anchor = MSO_ANCHOR.MIDDLE
    cell.margin_left = cell.margin_right = I(0.08)
    cell.margin_top = cell.margin_bottom = I(0.02)
    p = cell.text_frame.paragraphs[0]
    p.alignment = align
    width = 0.0
    for (t, sz, col, bold) in runs:
        r = p.add_run()
        r.text = t
        r.font.size = Pt(sz)
        r.font.bold = bold
        r.font.color.rgb = col
        r.font.name = FONT
        set_ea(r)
        width += est_w(t, sz)
    if width > avail:
        OVERFLOW.append(f"单元格宽 {width:.2f} > {avail:.2f}in: {''.join(t for (t, _, _, _) in runs)}")


def flow_rows(groups, avail, label_w=0.0, gap=0.08, pad=0.1):
    cx, rows = label_w, 1
    for runs in groups:
        w = runs_w(runs, pad)
        if cx > label_w and cx + w > avail:
            cx, rows = label_w, rows + 1
        cx += w + gap
    return rows


# ═══════════════════════════ 第 2 页: 架构与完成情况 ═══════════════════════════
def C(n, name, st=OK, new=False):
    return (n, name, st, new)


def chip_runs(c):
    n, name, st, new = c
    return [(f"{n} ", 9, TEAL_DK if new else PRIMARY, True),
            (name, 9.5, INK if new else BODY, new),
            (f" {st}", 9, ST_COLOR[st], True)]


# (标题, 说明, [(行标签, [chip...])], 与说明同排的 chip)
LAYERS = [
    (None, "时间窗内的数据当作编译期常量，特化失败回退 AOT", [], C(1, "时间窗常量 + 运行时特化")),
    (None, "ejit_entry / ejit_dim / ejit_free_dim / ejit_period_const / ejit_group / ejit_bound_ptr / ejit_guard",
     [], C(2, "Clang 7 属性标注面")),
    ("AOT 编译期（两阶段）", None, [
        ("O2/O3 前", [C(3, "bitcode 提取 + 闭包瘦身"), C(4, "may_const 双重保留 + 预优化"), C(5, "协调器 PASS5")]),
        ("O2/O3 后", [C(6, "Period 注册"), C(7, "Wrapper + 稠密索引 + 哨兵 0 分支"),
                  C(8, "生命周期护栏"), C(9, "双轨注册")]),
    ], None),
    ("运行时特化引擎", None, [(None, [
        C(10, "编译缓存"), C(11, "编译调度器"), C(12, "Bitcode 加载器"), C(13, "优化流水线"),
        C(14, "PASS6 特化替换 ★"), C(15, "OrcJIT 引擎"), C(16, "4K 页封固 + near/far 代码池"),
        C(17, "Inline Cache 共享 cell 表")])], None),
    ("异步编译调度 · Taskpool + 在线 PGO", None, [(None, [
        C(18, "纯异步调度"), C(19, "跨核共享 worker"), C(20, "无锁队列 + 去重 + 分桶"),
        C(21, "三层 Tier 在线 PGO"), C(22, "Value Profiling"),
        C(29, "代表采样 + T2 共享 ★", PEND, True), C(30, "保留维度 + 版本哈希", PEND, True),
        C(31, "选择性多版本特化", PEND, True)])], None),
    ("横切支柱", None, [(None, [
        C(23, "稠密槽注册表"), C(24, "SRE 平台抽象"), C(25, "并发原语"), C(26, "诊断观测"),
        C(27, "LLVM 裁剪"), C(28, "BareMetal 裸核"), C(32, "旧模式退役 · 路径合并", OK, True)])], None),
]


def page_overview(ws, commits, n_total, n_done, n_pend):
    s = slide()
    header(s, "EJIT 整体架构与完成情况",
           "EmbeddedJIT · 时间窗常量 + 运行时特化 · 2026.05 – 2026.12 · 青色为本期新增")
    lx, lw, y, gap, label_w = M, 8.5, 1.16, 0.07, 0.86
    inner = lw - 0.36 - label_w
    for (title, sub, rows, inline) in LAYERS:
        groups = [[chip_runs(c) for c in chips] for (_, chips) in rows]
        n_rows = sum(flow_rows(g, inner, label_w if label else 0) for (label, _), g in zip(rows, groups))
        h = 0.05 + 0.28 + (0.2 if sub else 0) + n_rows * 0.31 + 0.03
        card(s, lx, y, lw, h)
        ty = y + 0.05
        if inline:
            chip(s, lx + 0.18, ty, chip_runs(inline), fill=TEAL_TINT if inline[3] else PRIM_TINT, line=None)
        else:
            txt(s, lx + 0.18, ty, lw - 0.3, 0.28, [[(title, 12, INK, True)]], anchor=MSO_ANCHOR.MIDDLE, check=True)
        ty += 0.28
        if sub:
            txt(s, lx + 0.18, ty, lw - 0.3, 0.2, [[(sub, 9, MUTED, False)]], anchor=MSO_ANCHOR.MIDDLE, check=True)
            ty += 0.2
        for (label, _), g in zip(rows, groups):
            lw_ = label_w if label else 0
            if label:
                txt(s, lx + 0.18, ty, label_w - 0.06, 0.26, [[(label, 9.5, PRIM_DK, True)]],
                    anchor=MSO_ANCHOR.MIDDLE, check=True)
            ty += 0.31 * flow(s, lx + 0.18, ty, inner, g, label_w=lw_)
        y += h + gap
    x = lx + 0.18
    x += pill(s, x, y + 0.02, [(OK + " 已实现使用", 9, GREEN, True)], GREEN_TINT, h=0.26) + 0.1
    x += pill(s, x, y + 0.02, [(PEND + " 已合入 · 板端验收中", 9, AMBER_DK, True)], AMBER_TINT, h=0.26) + 0.1
    x += chip(s, x, y + 0.02, [("本期新增", 9, TEAL_DK, True)], fill=TEAL_TINT, line=None) + 0.1
    txt(s, x, y + 0.02, 2.0, 0.26, [[("★ 核心价值", 9, PRIM_DK, True)]], anchor=MSO_ANCHOR.MIDDLE, inset=0)

    # 右栏: 完成情况 + 工作量
    rx = lx + lw + 0.18
    rw = 13.333 - M - rx
    ry = 1.16
    txt(s, rx, ry, rw, 0.3, [[("完成情况", 12.5, INK, True)]], anchor=MSO_ANCHOR.MIDDLE)
    ry += 0.34
    rect(s, rx, ry, rw, 0.84, PRIM_TINT)
    for i, (v, k) in enumerate([(str(n_total), "个技术点"), ("6", "个层域")]):
        bx = rx + 0.2 + i * 1.85
        txt(s, bx, ry, 0.72, 0.84, [[(v, 30, PRIM_DK, True)]], anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
        txt(s, bx + 0.72, ry, 1.0, 0.84, [[(k, 10, BODY, False)]], anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
    ry += 0.96
    for (v, k, d, col, tint) in [(str(n_done), "已实现使用", "代码完成并接入", GREEN, GREEN_TINT),
                                 (str(n_pend), "已合入 · 板端验收中", "本期新增的代码复用能力", AMBER, AMBER_TINT)]:
        rect(s, rx, ry, rw, 0.56, tint)
        txt(s, rx + 0.18, ry, 0.6, 0.56, [[(v, 20, col, True)]], anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
        txt(s, rx + 0.78, ry + 0.04, rw - 0.9, 0.26, [[(k, 10.5, INK, True)]], anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
        txt(s, rx + 0.78, ry + 0.29, rw - 0.9, 0.22, [[(d, 8, MUTED, False)]], anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
        ry += 0.64
    txt(s, rx, ry, rw, 0.3, [[("工作量数据", 12.5, INK, True)]], anchor=MSO_ANCHOR.MIDDLE)
    ry += 0.32
    work = [
        (fmt_k(ws["added"]) + " 行", "全部增量"), (fmt_k(ws["code"]) + " 行", "代码增量"),
        (fmt_k(ws["test"]) + " 行", "测试 / 验证"), (f"{commits}+", "EJIT 提交"),
        (str(MERGED_PRS), "已合并 PR"), (str(ws["docs"]), "设计文档"),
        ("7 个", "Clang 属性"), ("1,022 个", "gtest 用例"),
        ("83 个", "lit 用例"), ("40 个", "集成测试"),
        ("aarch64_be", "SRE 裸核"), ("spec5", "开发主线"),
    ]
    tw = (rw - 0.1) / 2
    for i, (v, k) in enumerate(work):
        tile(s, rx + (i % 2) * (tw + 0.1), ry + (i // 2) * 0.5, tw, 0.46, v, k)
    footer(s, 2)


# ═══════════════════════════ 第 3 页: 里程碑时间轴 ═══════════════════════════
MILESTONES = [
    ("05.09", "项目立项"), ("05.25", "AOT + 运行时主体"), ("06.16", "demo 打通"),
    ("06.22", "跨核共享 taskpool"), ("07.11", "在线 PGO 设计"), ("07.22", "Inline Cache 直跳"),
    ("08.03", "代码池 4K 封固"), ("08.14", "Value Profiling"), ("08.25", "bound_ptr 上板"),
    ("09.04", "PGO 批量发布"), ("09.15", "free_dim 特化"),
    ("09.16", "代码复用主机验收"), ("10.22", "指针 period 特化"), ("10.28", "JIT 流水线向量化"),
    ("11.13", "局部 free_dim 特化"), ("11.26", "旧模式退役 · 属性统一"), ("11.30", "代表共享板端运行"),
    ("12.08", "字段折叠验证"), ("12.17", "选择性多版本合入"),
]
OLD_NODES = 11   # 前 11 个是上一版汇报已有的里程碑


def page_timeline(ws, commits):
    s = slide()
    header(s, "里程碑：从基础能力到多版本代码复用",
           "2026.05 – 2026.12 · 上半段建成端到端能力，本期深化特化并合入代码复用")
    n = len(MILESTONES)
    x0, x1, ly = M + 0.66, 13.333 - M - 0.66, 3.5
    step = (x1 - x0) / (n - 1)
    cut = x0 + step * (OLD_NODES - 0.5)
    bands = [
        (M, cut - M, PRIM_TINT, PRIM_DK, "2026.05 – 2026.09 · 基础能力建成",
         "属性标注 → AOT 两阶段 → 运行时特化引擎 → 跨核共享 taskpool → 在线 PGO"),
        (cut, 13.333 - M - cut, TEAL_TINT, TEAL_DK, "本期 2026.09 – 2026.12 · 特化深化与代码复用",
         "指针 period · 局部 free_dim · NEON 向量化 · 旧模式退役 · 多版本代码复用"),
    ]
    for (bx, bw, tint, col, title, desc) in bands:
        rrect(s, bx, 1.2, bw - 0.06, 0.92, tint, line=None, radius=0.08)
        txt(s, bx + 0.2, 1.26, bw - 0.46, 0.3, [[(title, 12, col, True)]], anchor=MSO_ANCHOR.MIDDLE, check=True)
        txt(s, bx + 0.2, 1.56, bw - 0.46, 0.5, [[(desc, 8.5, BODY, False)]], anchor=MSO_ANCHOR.MIDDLE, check="multi")
    rect(s, x0, ly, cut - x0, 0.03, PRIM_TINT2)
    rect(s, cut, ly, x1 - cut, 0.03, TEAL)
    for i, (date, label) in enumerate(MILESTONES):
        cx, col = x0 + step * i, (PRIMARY if i < OLD_NODES else TEAL)
        oval(s, cx - 0.09, ly - 0.075, 0.18, col, line=WHITE, line_w=1.2)
        date_box = (cx - 0.4, 0.8, 0.24)
        name_box = (cx - 0.65, 1.3, 0.28)
        if i % 2 == 0:   # 上方: 名称在上, 日期贴线
            txt(s, name_box[0], ly - 0.7, name_box[1], name_box[2], [[(label, 8.5, INK, True)]],
                align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.BOTTOM, check=True, inset=0)
            txt(s, date_box[0], ly - 0.4, date_box[1], date_box[2], [[(date, 9, col, True)]],
                align=PP_ALIGN.CENTER, check=True, inset=0)
        else:
            txt(s, date_box[0], ly + 0.17, date_box[1], date_box[2], [[(date, 9, col, True)]],
                align=PP_ALIGN.CENTER, check=True, inset=0)
            txt(s, name_box[0], ly + 0.42, name_box[1], name_box[2], [[(label, 8.5, INK, True)]],
                align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.TOP, check=True, inset=0)

    ty = 4.62
    txt(s, M, ty, CW, 0.3, [[("本期概览", 12.5, INK, True), (f"   2026.09.16 – {REPORT_DATE}", 10, MUTED, False)]],
        anchor=MSO_ANCHOR.MIDDLE, check=True)
    stats = [("+" + str(MERGED_PRS_THIS_PERIOD), "已合并 PR"), (f"+{commits}", "EJIT 提交"),
             (f"+{ws['added'] / 1000 - PREV_ADDED_K:.1f}K 行", "全部增量"),
             (f"+{ws['docs'] - PREV_DOCS}", "设计文档"), ("+4", "技术点")]
    sw_ = (CW - 4 * 0.1) / 5
    for i, (v, k) in enumerate(stats):
        x = M + i * (sw_ + 0.1)
        rect(s, x, ty + 0.38, sw_, 0.62, ROW_ALT, line=BORDER, line_w=0.5)
        txt(s, x + 0.14, ty + 0.38, sw_ - 0.2, 0.62, [[(v, 17, TEAL_DK, True), ("  " + k, 9.5, BODY, False)]],
            anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
    lines = [
        ("特化能力扩展", ["指针形态 period 与未知边界指针见证折叠", "局部变量 free_dim 的值边界", "JIT 流水线开启 NEON 向量化"]),
        ("运行时简化", ["同步编译、私有 taskpool 等旧模式退役", "注册 · 编译 · 缓存查找路径合并", "属性词汇统一，后端裁剪稳定开关"]),
        ("多版本代码复用", ["代表采样 + 精确 T2 共享", "保留维度 + 版本哈希 + 字段折叠", "选择性多版本特化（按入口名单）"]),
    ]
    cw = (CW - 2 * 0.14) / 3
    for i, (title, items) in enumerate(lines):
        x = M + i * (cw + 0.14)
        card(s, x, 5.78, cw, 1.2, bar=TEAL, fill=ROW_ALT)
        txt(s, x + 0.18, 5.82, cw - 0.3, 0.28, [[(title, 11, TEAL_DK, True)]], anchor=MSO_ANCHOR.MIDDLE, check=True)
        txt(s, x + 0.18, 6.12, cw - 0.3, 0.82, [[("· " + it, 9, BODY, False)] for it in items], check="multi", inset=0)
    footer(s, 3)


# ═══════════════════════════ 第 4–5 页: 详细技术项 ═══════════════════════════
# (编号, 技术点, 层, 状态, 关键设计决策 / 验证, 是否本期新增)
ITEMS = [
    (1, "时间窗常量 + 运行时特化", "全局", OK, "立身之本: 时间窗内数据当编译期常量特化, 失败回退 AOT", False),
    (2, "Clang 7 属性标注面", "前端", OK, "ejit_entry / ejit_dim / ejit_free_dim / ejit_period_const / ejit_group / ejit_bound_ptr / ejit_guard", False),
    (3, "bitcode 提取 + 闭包瘦身 PASS1", "AOT", OK, "8.20 外链化: 大 helper 转 declaration + AOT 注册; 9.01 entry 定义前置", False),
    (4, "may_const 双重保留 + AOT 预优化", "AOT", OK, "LLVM 层 kind 保留 + GV 偏移回退(v1.7) + reAnnotate; PASS1↔PASS6 纽带", False),
    (5, "AOT 协调器 PASS5", "AOT", OK, "调度 PASS2→3→4 + hasAnyEjitMetadata 快速返回 + 一致性诊断", False),
    (6, "Period / 静态变量注册 PASS2", "AOT", OK, "生成 ejit_register_period_array / static_var 注册调用", False),
    (7, "Wrapper + 稠密索引 + 哨兵 0 分支 PASS3", "AOT", OK, "8.25 哨兵 wrapper(NumDims≤2 无分支); 静态注册表强制指纹(8.28)", False),
    (8, "时间窗生命周期护栏 PASS4", "AOT", OK, "ejit_guard 函数入口 deactivate / 出口 activate, 同序配对", False),
    (9, "双轨运行时注册体系", "AOT", OK, "global_ctors 构造器 + __ejit_registry_*[] 静态表(裸核); 强制静态注册重建", False),
    (10, "编译缓存 LRU", "运行时", OK, "iterator 内嵌 O(1); cacheKey = funcIdx<<32 | dims; 三重上限 + period 失效", False),
    (11, "编译调度器 CompileDriver", "运行时", OK, "热路径单哈希查缓存, miss 走 compileCold(解码 / 验证 / 编译 / 入缓存)", False),
    (12, "Bitcode 加载器 ModuleLoader", "运行时", OK, "funcIdx 稠密键; 缓存 period 元数据; 初始化闭包保留间接目标(9.07)", False),
    (13, "JIT 优化流水线 EJitOptimizer", "运行时", OK, "对齐 vs O2 差距: 模块 cleanup + 向量化; 10.28 开启 NEON 向量化(#250)", False),
    (14, "特化替换 PASS6 ★", "运行时", OK, "may_const GEP + bound_ptr 快照 + free_dim 见证 + 绝对地址(9.15); 10–11 月新增指针 period 与指针见证折叠", False),
    (15, "OrcJIT 引擎 EJitOrcEngine", "运行时", OK, "LLJIT + JITLink; per-cacheKey JITDylib; fnSize 符号捕获上限 32(9.03)", False),
    (16, "4K 页封固 + near/far 代码池", "运行时", OK, "可执行页按 4K 封固; 最终代码进镜像内 near 固定池, T1 进 far 动态池", False),
    (17, "Inline Cache 共享 cell 表", "运行时", OK, "8.10 表入跨核共享段 + 置零失效直达所有核; 9.22 全表占用诊断(#238)", False),
    (18, "纯异步调度（单 worker）", "taskpool", OK, "同步编译与私有池已退役(#268); 业务线程入队即返回 AOT fallback", False),
    (19, "跨核共享单 worker taskpool", "taskpool", OK, "固定 worker 核(生产 preset 核 6); CAS 选举 owner; POD 共享 blob", False),
    (20, "无锁队列 + 去重 + 分桶缓存", "taskpool", OK, "Vyukov MPSC; 32 桶隔离 rehash; 缓存命中查询 9.0 ns, 深槽位 −36%", False),
    (21, "三层 Tier 在线 PGO", "taskpool", OK, "T1 插桩采样 64 次 → T2 PGOUse 批量发布; 12.17 计数分片 + 可配置采样间隔(#287)", False),
    (22, "Value Profiling 带护栏特化", "taskpool", OK, "8.14 三类 site(indirect-call / memop / loop-bound)采集 + Tier-2 guard 热路径", False),
    (29, "代表采样 + 精确 T2 共享 ★", "taskpool", PEND, "同组多 cell 共用一次代表 T1 采样, 最终 IR 与绑定精确比较后共享物理 T2; 12.17 合入 spec5(#287)", True),
    (30, "保留维度 + 版本哈希 + 字段折叠", "taskpool", PEND, "保留 cell/TRP 实参, 等值字段折叠; 稳定根 / 等价地址选择 / 配置访问器可折; 12.08 服务器验证", True),
    (31, "选择性多版本特化", "taskpool", PEND, "名单入口走传统多版本特化, 其余入口走保留维度 + 代表共享; 不改初始化 API 与 AOT wrapper", True),
    (23, "稠密槽注册表管理", "横切", OK, "注册期单线程分配稠密槽; 强制静态注册映射 + 注册指纹 follow-up(8.31)", False),
    (24, "SRE 平台抽象层", "横切", OK, "头抽象 + 链接择一; enable_rw / enable_ex / split_2m_to_4k 已接入", False),
    (25, "并发原语层", "横切", OK, "EJitAtomic(__atomic_*) / EJitRwLock(双变量) / EJitIpcLock(短临界区)", False),
    (26, "诊断观测体系", "横切", OK, "4 级日志 + IR/ASM dump + 分支审计; 诊断移出热路径, 函数体计时插桩已移除(#268)", False),
    (27, "LLVM 裁剪三层体系", "横切", OK, "源码裁剪 + PassBuilder + lipo; 53.a(117MB) → 单 ejit.o 30MB(aarch64); 稳定开关(#269)", False),
    (28, "BareMetal 裸核运行时", "横切", OK, "EJIT_FREESTANDING; no-op std 头 + POSIX 桩库; std::mutex → BareMetalMutex", False),
    (32, "旧模式退役与编译路径合并", "横切", OK, "同步编译 / 私有池 / 定长 wrapper 入口与计时器退役; 注册·编译·缓存查找合并(#268)", True),
]


def page_table(page, items, subtitle):
    s = slide()
    header(s, f"详细技术项（{page - 3}/2）", subtitle)
    cols = [(0.5, PP_ALIGN.CENTER), (3.0, PP_ALIGN.LEFT), (0.85, PP_ALIGN.CENTER),
            (1.1, PP_ALIGN.CENTER), (7.041, PP_ALIGN.LEFT)]
    heights = (0.34, 0.296)
    gf = s.shapes.add_table(len(items) + 1, len(cols), I(M), I(1.16), I(CW),
                            I(heights[0] + len(items) * heights[1]))
    tbl = gf.table
    tbl.first_row = False
    tbl.horz_banding = False
    style = tbl._tbl.tblPr.find(qn("a:tableStyleId"))
    if style is not None:
        style.text = NO_STYLE
    for i, (w, _) in enumerate(cols):
        tbl.columns[i].width = I(w)
    tbl.rows[0].height = I(heights[0])
    for r, (name, (_, align)) in enumerate(zip(["#", "技术点", "层", "状态", "关键设计决策 / 验证"], cols)):
        fill_cell(tbl.cell(0, r), [(name, 10, PRIM_DK, True)], PRIM_TINT, align, cols[r][0] - 0.16,
              [("B", PRIMARY, 1.0)])
    for i, (no, name, layer, st, note, new) in enumerate(items):
        tbl.rows[i + 1].height = I(heights[1])
        bg = TEAL_TINT if new else (ROW_ALT if i % 2 == 0 else WHITE)
        star = "★" in name
        cells = [
            [(str(no), 9.5, TEAL_DK if new else PRIMARY, True)],
            [(name.replace(" ★", ""), 9.5, INK, True)] + ([("  ★", 10, TEAL if new else PRIMARY, True)] if star else []),
            [(layer, 9, PRIM_DK, True)],
            [(st + " ", 9, ST_COLOR[st], True), (ST_NAME[st], 9, ST_COLOR[st], False)],
            [(note, 9, INK if new else BODY, False)],
        ]
        for c, (runs, (_, align)) in enumerate(zip(cells, cols)):
            fill_cell(tbl.cell(i + 1, c), runs, bg, align, cols[c][0] - 0.16, [("B", BORDER, 0.5)])
    y = 1.16 + heights[0] + len(items) * heights[1] + 0.1
    x = M
    x += pill(s, x, y, [(OK + " 已实现使用", 9, GREEN, True)], GREEN_TINT, h=0.26) + 0.1
    x += pill(s, x, y, [(PEND + " 已合入 · 板端验收中", 9, AMBER_DK, True)], AMBER_TINT, h=0.26) + 0.1
    x += chip(s, x, y, [("本期新增", 9, TEAL_DK, True)], fill=TEAL_TINT, line=None) + 0.1
    txt(s, x, y, CW - (x - M), 0.26, [[("★ 核心价值", 9, PRIM_DK, True),
                                       ("    状态依据：已合并 PR 与设计文档中的验证记录", 8.5, MUTED, False)]],
        anchor=MSO_ANCHOR.MIDDLE, check=True, inset=0)
    footer(s, page)


# ═══════════════════════════ 第 6 页: 验证与实测 ═══════════════════════════
DATA_COLS = [
    ("板端 · SRE 裸核（aarch64_be）", PRIM_DK, PRIM_TINT, [
        ("594 → 290", "逻辑 T2 版本 → 物理代码对象",
         "99 个入口 × 6 个 cell：60 个入口的 6 个成员全部共享，1 个一分为二，38 个独立生成。代码对象计数，不是加速比。"),
        ("100 个", "采样会话完成",
         "每个会话 64 次真实调用；此前采样准入阻塞的问题已复现并修复，本次队列与请求全部排空。"),
        ("38 / 99", "入口未能共享代码",
         "36 个因含已定义数据、2 个因内联汇编而独立生成——这是共享的适用边界。"),
    ]),
    ("AArch64 服务器 · Neoverse-N2（合成用例）", TEAL_DK, TEAL_TINT, [
        ("4680 → 131", "逻辑 T2 版本 → 代表采样会话",
         "130 个入口 × 6 cell × 6 TRP 的混合压力：T1 采样编译由每版本一次降为每组一次（−97%）。"),
        ("12 / 16", "保留维度与普通特化机器码一致",
         "等值的配置访问器可折叠：指针返回访问器 5.83 → 2.04 ns/次（普通特化 2.04）；入口 172 → 48 字节。"),
        ("906 / 0", "选择性多版本回归 通过 / 失败",
         "含 6 个选择性路由用例与真实的 64 次采样配额；同期原生全套回归 438/438。"),
    ]),
    ("开销与体积 · aarch64（-Os 构建）", AMBER_DK, AMBER_TINT, [
        ("4 – 9 条", "wrapper 命中路径指令数（0–4 维）",
         "多版本 Inline Cache 直跳：0 维 4 条、1 维 5 条、2 维 6 条、3 维 8 条、4 维 9 条。"),
        ("9.0 ns", "缓存命中查询（0 维，119 条指令）",
         "seqlock 版共享缓存；深槽位（第 15 槽）优化后 23.4 → 15.1 ns（−36%）。aarch64 主机 perf stat。"),
        ("117 → 30 MB", "53 个 .a → 单个 ejit.o",
         ".text 14.4 → 10.1 MB；x86 最终二进制 21 MB（裁剪前约 30 MB）。"),
    ]),
]


def page_data():
    s = slide()
    header(s, "验证与实测数据", "按测试环境分开标注 · 板端数据是代码对象计数，业务加速比尚未实测")
    cw = (CW - 2 * 0.14) / 3
    for i, (title, col, tint, kpis) in enumerate(DATA_COLS):
        x = M + i * (cw + 0.14)
        rect(s, x, 1.18, cw, 4.42, WHITE, line=BORDER, line_w=0.6)
        rect(s, x, 1.18, cw, 0.42, tint)
        txt(s, x + 0.16, 1.18, cw - 0.3, 0.42, [[(title, 10, col, True)]], anchor=MSO_ANCHOR.MIDDLE, check=True)
        y = 1.74
        for (v, k, note) in kpis:
            txt(s, x + 0.18, y, cw - 0.36, 0.42, [[(v, 22, col, True)]], anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
            txt(s, x + 0.18, y + 0.44, cw - 0.36, 0.26, [[(k, 10.5, INK, True)]], anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
            txt(s, x + 0.18, y + 0.72, cw - 0.36, 0.54, [[(note, 9, BODY, False)]], check="multi", inset=0)
            y += 1.28
    y = 5.78
    txt(s, M, y, 1.5, 0.3, [[("回归与压力验证", 10, INK, True)]], anchor=MSO_ANCHOR.MIDDLE, check=True)
    x = M + 1.5
    for (v, k, tint, col) in [("438 / 438", "原生全套回归", GREEN_TINT, GREEN),
                              ("1000 / 1000", "并发压力（独立进程）", GREEN_TINT, GREEN),
                              ("1,022 · 83 · 40", "gtest · lit · 集成测试", PRIM_TINT, PRIM_DK),
                              ("待实测", "板端业务加速比 · I-cache refill", AMBER_TINT, AMBER_DK)]:
        x += chip(s, x, y, [(v + "  ", 10, col, True), (k, 8.5, BODY, False)],
                  fill=tint, line=None, h=0.3, pad=0.14) + 0.12
    txt(s, M, 6.28, CW, 0.6, [[
        ("出处：EJIT_REPRESENTATIVE_ASYNC_SAMPLING.md · EJIT_CONFIG_ACCESSOR_PERFORMANCE_20261208.md · "
         "EJIT_SELECTIVE_MULTI_VERSION.md · EJIT_CACHE_QUERY_PERF.md · EJIT_ICACHE_MULTIVERSION.md · EJIT_LIBRARY_TRIMMING.md",
         7.5, MUTED, False)]], check="multi")
    footer(s, 6)


# ═══════════════════════════ 第 7 页: 后续工作规划 ═══════════════════════════
REVIEW = [  # 上期(2026.09)规划 12 项的完成情况
    (OK, "特化面扩展"), (OK, "诊断完善"), (OK, "裁剪体积"), (OK, "spec4 → spec5"),
    (PEND, "压测长稳"), (PEND, "收益基线"), (PEND, "PGO go/no-go"), (PEND, "Benchmark 体系"),
    (PEND, "平台固化"), (TODO, "PMU 实测"), (TODO, "安全护栏"), (TODO, "论文 / 专利"),
]
PHASES = [
    ("近期：板端验收与收益量化", "1–2 月", TEAL_DK, TEAL, [
        ("板端验收", "代表共享 / 选择性多版本在业务负载上的正确性与前后对比"),
        ("PMU 实测", "I-cache / D-cache refill 率与分支预测基线上板采集"),
        ("收益量化", "关闭保留模式与普通特化的差距（动态下标等 4 个未一致模式）"),
        ("合并率度量", "比较各成员 T2 的折叠站点序列，为多小区代码合一定投入"),
    ]),
    ("中期：固化与简化", "1 个季度", PRIM_DK, PRIMARY, [
        ("多小区代码合一", "按入口选择合并策略，插装采集 period_const 值后比较"),
        ("正确性加固", "may_const 替换的 worker 侧验证与 ASAN 证据"),
        ("代码质量", "JIT 流水线补齐循环展开与向量化，按目标核调优"),
        ("诊断固化", "折叠快照、复用差异诊断纳入交付包"),
    ]),
    ("远期：工程交付", "半年内", VIOLET, VIOLET, [
        ("交付链", "BE SDK 包与安装版 Clang 重建，版本一致性校验"),
        ("运行库瘦身", "自定义 EPC + JITLinkMemoryManager，映射符号剥离"),
        ("安全护栏", "注册冻结、符号白名单、内存权限切换保护"),
        ("论文 / 专利", "时间窗常量 + 运行时特化 + 裁剪 JIT 的体系化总结"),
    ]),
]
DELIVERABLES = [
    ("板端验收报告", "业务负载前后对比 / watchdog trace"),
    ("收益量化表", "命中率 / 耗时 / 代码对象数 / 体积"),
    ("裁剪构建包", "ejit.o / 预设 / 安装版 Clang"),
    ("可复现验证包", "板端用例 + 折叠快照 + 回归"),
]


def page_roadmap():
    s = slide()
    header(s, "后续工作规划", "从代码合入 → 板端验收 → 收益量化 → 可交付工程化")
    rrect(s, M, 1.16, CW, 0.46, PRIM_TINT, line=None, radius=0.3)
    txt(s, M, 1.16, CW, 0.46, [[("目标：形成可复现的 EJIT 闭环证据链 —— ", 11.5, PRIM_DK, True),
                               ("板端可验收  /  收益可量化  /  交付可裁剪", 11.5, INK, True)]],
        align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE, check=True)

    y = 1.76
    txt(s, M, y, 1.25, 0.62, [[("上期规划回顾", 10.5, INK, True)], [("2026.09 规划 12 项", 8, MUTED, False)]],
        anchor=MSO_ANCHOR.MIDDLE, check="multi", inset=0)
    groups = [[(st + " ", 9, ST_COLOR[st], True), (name, 8.5, MUTED if st == TODO else BODY, False)]
              for (st, name) in REVIEW]
    rows = flow(s, M + 1.3, y + 0.02, 8.95, groups, pitch=0.33, h=0.27)
    sx = M + 10.4
    rect(s, sx, y + 0.02, 13.333 - M - sx, 0.58, GREEN_TINT)
    txt(s, sx, y + 0.02, 13.333 - M - sx, 0.58,
        [[("4", 15, GREEN, True), (" 已完成    ", 8.5, BODY, False), ("5", 15, AMBER, True),
          (" 进行中    ", 8.5, BODY, False), ("3", 15, MUTED, True), (" 未启动", 8.5, BODY, False)]],
        align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)

    y0 = y + 0.02 + 0.33 * (rows - 1) + 0.27 + 0.2
    gap = 0.16
    colw = (CW - 2 * gap) / 3
    tints = {TEAL: TEAL_TINT, PRIMARY: PRIM_TINT, VIOLET: VIOLET_TINT}
    for idx, (title, span, text_col, bar, items) in enumerate(PHASES):
        x = M + idx * (colw + gap)
        rect(s, x, y0, colw, 0.4, tints[bar])
        txt(s, x + 0.14, y0, colw - 0.28, 0.4, [[(title, 11.5, text_col, True), ("   ·  " + span, 9.5, BODY, False)]],
            anchor=MSO_ANCHOR.MIDDLE, check=True)
        cy = y0 + 0.5
        for no, (name, desc) in enumerate(items, 1):
            card(s, x, cy, colw, 0.68, bar=bar, fill=ROW_ALT)
            txt(s, x + 0.16, cy, 0.34, 0.68, [[(str(no), 13, text_col, True)]],
                align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE, inset=0)
            txt(s, x + 0.54, cy + 0.04, colw - 0.66, 0.26, [[(name, 10.5, INK, True)]],
                anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
            txt(s, x + 0.54, cy + 0.31, colw - 0.66, 0.34, [[(desc, 8.5, BODY, False)]],
                anchor=MSO_ANCHOR.TOP, inset=0, check="multi")
            cy += 0.74
    dy = cy + 0.04
    txt(s, M, dy, CW, 0.24, [[("阶段性交付物", 10.5, INK, True)]], anchor=MSO_ANCHOR.MIDDLE)
    dw = (CW - 3 * 0.12) / 4
    for i, (name, desc) in enumerate(DELIVERABLES):
        x = M + i * (dw + 0.12)
        rect(s, x, dy + 0.28, dw, 0.54, PRIM_TINT)
        txt(s, x + 0.14, dy + 0.29, dw - 0.28, 0.24, [[(name, 10, PRIM_DK, True)]],
            anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
        txt(s, x + 0.14, dy + 0.53, dw - 0.28, 0.27, [[(desc, 8.5, BODY, False)]],
            anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
    footer(s, 7)


# ═══════════════════════════ 第 8 页: 编译器技术规划与畅想 ═══════════════════════════
PERF = [("1", "学习型 Inliner 可解释化", "蒸馏 MLGO 黑盒 → 决策树规则, 可审计 / 可移植"),
        ("2", "LLM Superoptimizer ★", "LLM propose + Alive2 verify, 重写 10-30 条指令"),
        ("3", "神经代价模型", "替代 RegAlloc / Scheduler 启发式(异构硬件撑不住)"),
        ("4", "PGO 无 profile 化", "GNN 预测分支频次, 让 PGO 民主化"),
        ("5", "自动发掘 Combine 规则 ★", "扫手写汇编 diff, 自动产真实 LLVM patch")]
SMALL = [("6", "学习型 Size Opt", "-Oz 继承者, MLGO 换 size reward"),
         ("7", "LTO 学习型死代码消除", "预测运行时不可达 symbol(冷代码后置)"),
         ("8", "AI 辅助 Pass 删除 / 瘦身", "定制 PassManager + 裁剪编译器 binary"),
         ("9", "IR 学习型压缩", "bitcode / MIR 专用字典, 分布式编译加速")]
RADICAL = [("夯", "自演化编译器", "编译时持续学习优化规则并固化进下版本, 传统编译器 5 年内或被淘汰", PRIM_DK, PRIM_TINT),
           ("夯", "Verified-by-Default", "AI 自动生成性质证明, 代码默认带形式化证书(无 UB / data race)", PRIM_DK, PRIM_TINT),
           ("顶级", "端到端可微编译器", "整条 pipeline 离散决策连续松弛, 端到端梯度优化运行时间", TEAL_DK, TEAL_TINT),
           ("顶级", "程序综合替代编译", "编译器重写算法本身(O(n²)→O(n log n)), I/O 等价 + profile 验证", TEAL_DK, TEAL_TINT),
           ("顶级", "神经符号混合 IR", "IR 节点可为神经嵌入, 中间阶段“模糊思考”后塌缩成符号", TEAL_DK, TEAL_TINT),
           ("人上人", "跨层联合优化", "打破 编译器 / OS / 硬件 分层抽象, AI 学跨层隐性接口", GREEN, GREEN_TINT),
           ("人上人", "多模态编译器", "读代码 + 注释 + commit + issue, 理解“程序意图”作优化信号", GREEN, GREEN_TINT)]


def page_vision():
    s = slide()
    header(s, "编译器的技术规划与畅想", "AI × 传统编译器 · 用 AI 改造编译器本身")
    rrect(s, M, 1.16, CW, 0.46, PRIM_TINT, line=None, radius=0.3)
    txt(s, M, 1.16, CW, 0.46, [[("用 AI 改造传统编译器本身（而非用编译器服务 AI）· 两大落点：", 11.5, PRIM_DK, True),
                               ("  ① 产出更优代码（性能）   ② 自身 / 产物更小更快（小型化）", 11.5, INK, True)]],
        align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE, check=True)
    lx, lw = M, 6.2
    txt(s, lx, 1.76, lw, 0.28, [[("渐进落地方向（9）", 12, INK, True), ("  ·  可工程化、能发论文、工业界会用", 9, MUTED, False)]],
        anchor=MSO_ANCHOR.MIDDLE, check=True)
    iy = 2.1
    for (label, group) in [("性能优化（让编译器产出更优代码）", PERF), ("小型化（编译器自身 / 产物更小更快）", SMALL)]:
        txt(s, lx, iy, lw, 0.26, [[(label, 10, PRIM_DK, True)]], anchor=MSO_ANCHOR.MIDDLE, check=True)
        iy += 0.28
        for (no, name, desc) in group:
            star = "★" in name
            card(s, lx, iy, lw, 0.37, fill=ROW_ALT)
            txt(s, lx + 0.16, iy, 0.3, 0.37, [[(no, 11, PRIMARY, True)]],
                align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE, inset=0)
            txt(s, lx + 0.5, iy, 2.4, 0.37, [[(name.replace(" ★", ""), 9.5, INK, True)] +
                ([("  ★", 10, PRIMARY, True)] if star else [])], anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
            txt(s, lx + 2.95, iy, lw - 3.05, 0.37, [[(desc, 8, BODY, False)]],
                anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
            iy += 0.405
        iy += 0.06

    rx = lx + lw + 0.22
    rw = 13.333 - M - rx
    txt(s, rx, 1.76, rw, 0.28, [[("颠覆性畅想（精选）", 12, INK, True), ("  ·  触及编译器根基假设", 9, MUTED, False)]],
        anchor=MSO_ANCHOR.MIDDLE, check=True)
    iy = 2.1
    for (tier, name, desc, col, tint) in RADICAL:
        card(s, rx, iy, rw, 0.55, bar=col)
        pill(s, rx + 0.16, iy + 0.125, [(tier, 8, col, True)], tint, h=0.3, pad=0.08)
        txt(s, rx + 0.82, iy + 0.03, rw - 0.96, 0.24, [[(name, 10.5, INK, True)]],
            anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
        txt(s, rx + 0.82, iy + 0.27, rw - 0.96, 0.24, [[(desc, 8, BODY, False)]],
            anchor=MSO_ANCHOR.MIDDLE, inset=0, check=True)
        iy += 0.61
    by = 6.5
    rect(s, M, by, CW, 0.48, PRIM_TINT)
    rect(s, M, by, 0.055, 0.48, PRIMARY)
    txt(s, M + 0.18, by, CW - 0.3, 0.48, [[("推荐切入路径   ", 10, PRIM_DK, True),
                                           ("① 快速出成果建声誉 → 自动挖 Combine 规则      ", 9, BODY, False),
                                           ("② 立大功 → LLM Superoptimizer（Alive2 兜底）      ", 9, BODY, False),
                                           ("③ 长跑 → 自演化 / Verified-by-Default", 9, BODY, False)]],
        anchor=MSO_ANCHOR.MIDDLE, check=True)
    footer(s, 8)


def page_cover():
    s = slide()
    oval(s, 9.1, 2.9, 5.6, PRIM_TINT)
    oval(s, 11.0, 4.7, 3.6, TEAL_TINT)
    oval(s, 7.9, 5.5, 2.3, AMBER_TINT)
    txt(s, M, 1.7, 8.0, 0.36, [[("述 职 汇 报 · 2026 年 度", 13, PRIM_DK, True)]], check=True)
    txt(s, M, 2.12, 8.6, 0.95, [[("EJIT 进展汇报", 44, INK, True)]], anchor=MSO_ANCHOR.MIDDLE, check=True)
    rect(s, M + 0.04, 3.22, 1.3, 0.06, PRIMARY)
    txt(s, M, 3.46, 8.6, 0.5, [[("EmbeddedJIT：时间窗常量 + 运行时特化", 20, BODY, False)]],
        anchor=MSO_ANCHOR.MIDDLE, check=True)
    txt(s, M, 4.04, 8.6, 0.36, [[("汇报周期  2026.05 – 2026.12", 14, MUTED, False)]], check=True)
    txt(s, M, 6.5, 8.0, 0.34, [[("汇报人：Dong JianQiang", 12, BODY, False), ("          " + REPORT_DATE, 12, MUTED, False)]],
        check=True)


def main():
    ws = collect_work_stats()
    commits = count_ejit_commits()
    page_cover()
    page_overview(ws, commits, len(ITEMS), sum(1 for it in ITEMS if it[3] == OK),
                  sum(1 for it in ITEMS if it[3] == PEND))
    page_timeline(ws, count_ejit_commits(PERIOD_START))
    page_table(4, ITEMS[:17], "范式 · 前端 · AOT 编译期 · 运行时特化引擎")
    page_table(5, ITEMS[17:], "异步编译调度 / Taskpool · 多版本代码复用 · 横切支柱")
    page_data()
    page_roadmap()
    page_vision()
    out = REPO_ROOT / "jit_design_doc" / f"EJIT进展_{TODAY:%Y%m%d}.pptx"
    prs.save(out)
    print("已生成:", out)
    print(f"共 {len(prs.slides)} 页; 增量 {fmt_k(ws['added'])} 行, [EJIT] 提交 {commits}")
    for w in OVERFLOW:
        print("溢出:", w)
    sys.exit(1 if OVERFLOW else 0)


if __name__ == "__main__":
    main()
