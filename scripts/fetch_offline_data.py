#!/usr/bin/env python3
"""Builds the offline snapshot shipped with AnimeS5.

The PS5 often sits behind a network where every Bangumi host fails DNS, so the
title carries a snapshot of the home page, the weekly calendar, a wider search
catalogue and the covers of the snapshot entries. Run this script whenever the
snapshot should be refreshed; it writes:

    assets/data/offline.json
    assets/data/covers/<id>.jpg
"""
import concurrent.futures
import json
import os
import re
import sys
import time
import urllib.parse
import urllib.request

MIRROR = "https://api.kazumi.fyi"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "assets", "data")
COVER_DIR = os.path.join(OUT_DIR, "covers")
POPULAR_PAGES = 8           # 8 x 100 = the full mirror catalogue
POPULAR_LIMIT = 240         # how many entries the bundled popular list shows
COVER_WIDTH = 220
DEFAULT_TAGS = ["日常", "原创", "校园", "搞笑", "奇幻", "百合", "恋爱", "悬疑",
                "热血", "后宫", "机战", "轻改", "偶像", "治愈", "异世界"]

UA = "AnimeS5/1.0 (PS5) (https://github.com/Lzyvd/AnimeS5)"


def get(url, timeout=25):
    request = urllib.request.Request(url, headers={"User-Agent": UA})
    with urllib.request.urlopen(request, timeout=timeout) as response:
        return response.read()


def pick_image(images):
    if not isinstance(images, dict):
        return ""
    for key in ("common", "large", "medium", "small", "grid"):
        value = images.get(key)
        if isinstance(value, str) and value:
            return value
    return ""


def parse_info_date(info):
    if not isinstance(info, str):
        return ""
    match = re.search(r"(\d{4})年(\d{1,2})月(\d{1,2})日", info)
    if match:
        return "%s-%02d-%02d" % (match.group(1), int(match.group(2)), int(match.group(3)))
    match = re.search(r"(\d{4})-(\d{1,2})-(\d{1,2})", info)
    if match:
        return "%s-%02d-%02d" % (match.group(1), int(match.group(2)), int(match.group(3)))
    return ""


def normalize(raw):
    """Flattens a mirror/next/official subject to AnimeS5's BangumiItem JSON."""
    if not isinstance(raw, dict):
        return None
    subject = raw.get("subject") if isinstance(raw.get("subject"), dict) else raw
    sid = subject.get("id")
    if not isinstance(sid, int) or sid <= 0:
        return None
    rating = subject.get("rating") if isinstance(subject.get("rating"), dict) else {}
    score = rating.get("score") if isinstance(rating.get("score"), (int, float)) else 0.0
    rank = rating.get("rank") if isinstance(rating.get("rank"), int) else 0
    tags = []
    for tag in subject.get("tags") or []:
        if isinstance(tag, dict) and isinstance(tag.get("name"), str):
            tags.append(tag["name"])
        elif isinstance(tag, str):
            tags.append(tag)
    meta = [t for t in (subject.get("metaTags") or []) if isinstance(t, str)]
    date = subject.get("date") or ""
    if not date and isinstance(subject.get("airtime"), dict):
        date = subject["airtime"].get("date") or ""
    if not date:
        date = parse_info_date(subject.get("info"))
    platform = subject.get("platform")
    if isinstance(platform, dict):
        platform = platform.get("type") or ""
    name_cn = subject.get("name_cn") or subject.get("nameCN") or ""
    return {
        "id": sid,
        "type": subject.get("type", 2),
        "name": subject.get("name") or "",
        "name_cn": name_cn,
        "summary": subject.get("summary") or "",
        "date": date,
        "rank": rank,
        "score": score,
        "image": pick_image(subject.get("images")) or subject.get("image") or "",
        "tags": tags,
        "metaTags": meta,
        "nsfw": bool(subject.get("nsfw", False)),
        "eps": subject.get("eps") or subject.get("episodes") or 0,
        "platform": platform or "",
    }


def fetch_popular_page(page):
    url = "%s/kazumi/v1/popular/subjects?limit=100&offset=%d" % (MIRROR, page * 100)
    try:
        data = json.loads(get(url).decode("utf-8"))
    except Exception as error:  # noqa: BLE001
        print("page %d failed: %s" % (page, error), file=sys.stderr)
        return []
    items = data.get("data", data) if isinstance(data, dict) else data
    return items if isinstance(items, list) else []


def fetch_calendar():
    url = "%s/p1/calendar" % MIRROR
    data = json.loads(get(url).decode("utf-8"))
    week = {}
    for day in range(1, 8):
        entries = data.get(str(day), [])
        week[str(day)] = [normalize(entry) for entry in entries]
        week[str(day)] = [item for item in week[str(day)] if item]
    return week


def fetch_cover(item_id, url):
    target = os.path.join(COVER_DIR, "%d.jpg" % item_id)
    if os.path.exists(target) and os.path.getsize(target) > 1024:
        return True
    encoded = urllib.parse.quote(url.split("://", 1)[-1], safe="")
    candidates = [
        "https://wsrv.nl/?url=%s&w=%d&output=jpg&q=72" % (encoded, COVER_WIDTH),
        "https://images.weserv.nl/?url=%s&w=%d&output=jpg&q=72" % (encoded, COVER_WIDTH),
    ]
    for candidate in candidates:
        try:
            data = get(candidate, timeout=25)
            if len(data) > 512 and data[:2] == b"\xff\xd8":
                with open(target, "wb") as handle:
                    handle.write(data)
                return True
        except Exception:  # noqa: BLE001
            continue
    print("cover failed: %d" % item_id, file=sys.stderr)
    return False


def main():
    os.makedirs(COVER_DIR, exist_ok=True)

    pages = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        for items in pool.map(fetch_popular_page, range(POPULAR_PAGES)):
            pages.append(items)

    catalog = []
    seen = set()
    for page in pages:
        for raw in page:
            item = normalize(raw)
            if not item or item["id"] in seen:
                continue
            seen.add(item["id"])
            catalog.append(item)

    popular = catalog[:POPULAR_LIMIT]
    calendar = fetch_calendar()

    # Covers: every popular entry and every calendar entry.
    cover_items = {}
    for item in popular:
        cover_items[item["id"]] = item
    for day_items in calendar.values():
        for item in day_items:
            cover_items.setdefault(item["id"], item)

    have_cover = set()
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        futures = {}
        for item in cover_items.values():
            if item["image"] and item["image"].startswith("http"):
                futures[pool.submit(fetch_cover, item["id"], item["image"])] = item["id"]
        for future in concurrent.futures.as_completed(futures):
            item_id = futures[future]
            try:
                if future.result():
                    have_cover.add(item_id)
            except Exception:  # noqa: BLE001
                pass

    def rewrite(items):
        for item in items:
            if item["id"] in have_cover:
                item["image"] = "offline:%d" % item["id"]

    rewrite(popular)
    rewrite(catalog)
    for day_items in calendar.values():
        rewrite(day_items)

    document = {
        "generated": time.strftime("%Y-%m-%d"),
        "tags": DEFAULT_TAGS,
        "popular": popular,
        "catalog": catalog,
        "calendar": calendar,
    }
    os.makedirs(OUT_DIR, exist_ok=True)
    with open(os.path.join(OUT_DIR, "offline.json"), "w", encoding="utf-8") as handle:
        json.dump(document, handle, ensure_ascii=False, separators=(",", ":"))

    # Drop covers that no longer belong to the snapshot.
    keep = {"%d.jpg" % i for i in have_cover}
    for name in os.listdir(COVER_DIR):
        if name.endswith(".jpg") and name not in keep:
            os.remove(os.path.join(COVER_DIR, name))

    size = os.path.getsize(os.path.join(OUT_DIR, "offline.json"))
    covers_size = sum(os.path.getsize(os.path.join(COVER_DIR, n)) for n in os.listdir(COVER_DIR))
    print("popular=%d catalog=%d covers=%d json=%.1fKB covers=%.1fMB" %
          (len(popular), len(catalog), len(have_cover), size / 1024.0, covers_size / 1048576.0))


if __name__ == "__main__":
    main()
