#!/usr/bin/env python3
"""Daily Tech + International + Finance News Brief generator for AI Passport (Passport OS).

Fetches live RSS feeds, summarizes via any OpenAI-compatible LLM (with zero-key fallback),
and synthesizes a broadcast-grade Chinese MP3 via edge-tts.

Outputs:
  <out_dir>/latest.json  - compact metadata + headlines (< 2 KB, ESP32-C3 friendly)
  <out_dir>/latest.mp3   - 24 kHz mono MP3 anchor narration (~300-500 KB)
"""

from __future__ import annotations

import asyncio
import datetime as dt
import html
import json
import os
import re
import sys
import urllib.request
import xml.etree.ElementTree as ET
from pathlib import Path

FEEDS: dict[str, list[tuple[str, str]]] = {
    "科技": [
        ("36氪", "https://36kr.com/feed"),
        ("IT之家", "https://www.ithome.com/rss/"),
        ("HackerNews", "https://hnrss.org/frontpage?count=6"),
    ],
    "国际": [
        ("BBC中文", "https://feeds.bbci.co.uk/zhongwen/simp/rss.xml"),
        ("纽约时报中文", "https://cn.nytimes.com/rss/"),
        ("AP World", "https://rsshub.app/apnews/topics/world-news"),
    ],
    "金融": [
        ("CNBC金融", "https://search.cnbc.com/rs/search/combinedcms/view.xml?partnerId=wrss01&id=10000664"),
        ("华尔街见闻", "https://dedicated.wallstreetcn.com/rss.xml"),
        ("Yahoo Finance", "https://finance.yahoo.com/news/rssindex"),
    ],
}

UA = "PassportOS-NewsBrief/1.0 (+https://github.com/folotoy)"


def strip_html(text: str) -> str:
    text = html.unescape(text or "")
    text = re.sub(r"<[^>]+>", " ", text)
    text = re.sub(r"\s+", " ", text).strip()
    return text


def fetch_rss(url: str, max_items: int = 5) -> list[dict[str, str]]:
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    with urllib.request.urlopen(req, timeout=15) as resp:
        data = resp.read()
    root = ET.fromstring(data)
    items: list[dict[str, str]] = []
    # RSS 2.0 <item> or Atom <entry>
    nodes = root.findall(".//item") or root.findall(".//{http://www.w3.org/2005/Atom}entry")
    for node in nodes[:max_items]:
        title_el = node.find("title")
        if title_el is None:
            title_el = node.find("{http://www.w3.org/2005/Atom}title")
        desc_el = node.find("description")
        if desc_el is None:
            desc_el = node.find("{http://www.w3.org/2005/Atom}summary")
        title = strip_html(title_el.text if title_el is not None else "")
        desc = strip_html(desc_el.text if desc_el is not None else "")
        if title:
            items.append({"title": title[:120], "summary": desc[:200]})
    return items


def collect_news() -> dict[str, list[dict[str, str]]]:
    collected: dict[str, list[dict[str, str]]] = {}
    for cat, sources in FEEDS.items():
        bucket: list[dict[str, str]] = []
        seen: set[str] = set()
        for src_name, url in sources:
            try:
                rows = fetch_rss(url, max_items=4)
                for r in rows:
                    key = r["title"][:24]
                    if key in seen:
                        continue
                    seen.add(key)
                    r["source"] = src_name
                    bucket.append(r)
                print(f"[OK] {cat}/{src_name}: {len(rows)} items")
            except Exception as exc:
                print(f"[WARN] {cat}/{src_name} failed: {exc}", file=sys.stderr)
            if len(bucket) >= 6:
                break
        collected[cat] = bucket[:6]
    return collected


def edition_label(now_bj: dt.datetime) -> str:
    h = now_bj.hour
    slot = "早间简报" if h < 11 else ("午间简报" if h < 16 else "晚间简报")
    return f"{slot} · {now_bj.strftime('%m/%d %H:%M')}"


def summarize_with_llm(collected: dict[str, list[dict[str, str]]], edition: str) -> tuple[str, list[dict[str, str]]] | None:
    api_key = os.environ.get("LLM_API_KEY", "").strip()
    if not api_key:
        return None
    api_url = os.environ.get("LLM_API_URL", "https://api.deepseek.com/v1/chat/completions").strip()
    model = os.environ.get("LLM_MODEL", "deepseek-chat").strip()

    prompt_lines = [f"当前时段：{edition}", "请根据以下实时抓取的科技、国际、金融快讯，生成一段自然流畅、适合中文电台主播朗读的简报。"]
    for cat, rows in collected.items():
        prompt_lines.append(f"\n【{cat}】")
        for r in rows:
            prompt_lines.append(f"- ({r['source']}) {r['title']}：{r['summary']}")

    system_prompt = (
        "你是专业中文电台新闻主播。请严格返回 JSON 对象（不要 markdown 代码块），包含两个字段：\n"
        "1. script: 350~480 字的中文口语播报稿，依次播报科技、国际、金融三板块核心要点，英文新闻需翻译为自然中文，禁止出现网址或特殊符号；\n"
        "2. items: 6 条精简中文标题数组（每板块 2 条），每项为 {\"cat\":\"科技\"|\"国际\"|\"金融\",\"title\":\"不超过22个汉字的标题\"}。"
    )
    payload = {
        "model": model,
        "temperature": 0.4,
        "response_format": {"type": "json_object"},
        "messages": [
            {"role": "system", "content": system_prompt},
            {"role": "user", "content": "\n".join(prompt_lines)},
        ],
    }
    req = urllib.request.Request(
        api_url,
        data=json.dumps(payload).encode("utf-8"),
        headers={
            "Authorization": f"Bearer {api_key}",
            "Content-Type": "application/json",
            "User-Agent": UA,
        },
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=45) as resp:
            body = json.loads(resp.read().decode("utf-8"))
        content = body["choices"][0]["message"]["content"]
        content = re.sub(r"^```(?:json)?\s*|\s*```$", "", content.strip())
        parsed = json.loads(content)
        script = str(parsed["script"]).strip()
        items = [
            {"cat": str(it["cat"])[:8], "title": str(it["title"]).strip()[:48]}
            for it in parsed["items"][:6]
            if isinstance(it, dict) and it.get("title")
        ]
        if script and items:
            print(f"[OK] LLM summary generated ({len(script)} chars, {len(items)} items)")
            return script, items
    except Exception as exc:
        print(f"[WARN] LLM summarization failed, using fallback: {exc}", file=sys.stderr)
    return None


def fallback_summary(collected: dict[str, list[dict[str, str]]], edition: str) -> tuple[str, list[dict[str, str]]]:
    items: list[dict[str, str]] = []
    parts = [f"你好，欢迎收听 AI Passport {edition}。"]
    for cat in ("科技", "国际", "金融"):
        rows = collected.get(cat) or []
        if not rows:
            continue
        parts.append(f"首先来看{cat}方面：" if cat == "科技" else f"接下来关注{cat}动态：")
        for r in rows[:2]:
            t = r["title"]
            items.append({"cat": cat, "title": t[:44]})
            parts.append(f"{t}。")
    parts.append("以上就是本期新闻简报的全部内容，祝你一切顺利。")
    return "".join(parts), items[:6]


async def synthesize_mp3(script: str, out_mp3: Path, voice: str) -> None:
    import edge_tts

    comm = edge_tts.Communicate(script, voice=voice, rate="+4%")
    await comm.save(str(out_mp3))


def main() -> None:
    out_dir = Path(sys.argv[1] if len(sys.argv) > 1 else "out")
    out_dir.mkdir(parents=True, exist_ok=True)

    tz_bj = dt.timezone(dt.timedelta(hours=8))
    now_bj = dt.datetime.now(tz_bj)
    edition = edition_label(now_bj)
    voice = os.environ.get("TTS_VOICE", "zh-CN-XiaoxiaoNeural").strip()

    collected = collect_news()
    res = summarize_with_llm(collected, edition) or fallback_summary(collected, edition)
    script, items = res

    mp3_path = out_dir / "latest.mp3"
    asyncio.run(synthesize_mp3(script, mp3_path, voice))
    mp3_size = mp3_path.stat().st_size
    print(f"[OK] Synthesized {mp3_path} ({mp3_size / 1024:.1f} KB, voice={voice})")

    meta = {
        "edition": edition,
        "updated_at": now_bj.isoformat(timespec="seconds"),
        "audio": "latest.mp3",
        "audio_bytes": mp3_size,
        "items": items,
    }
    json_path = out_dir / "latest.json"
    json_path.write_text(json.dumps(meta, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"[OK] Wrote {json_path} ({json_path.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
