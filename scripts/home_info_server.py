#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""主页信息服务端参考实现（城市/天气/农历黄历）。

为 ePaper 3.97 主页信息区提供统一数据源，设备端固件经 CONFIG_HOME_INFO_URL 拉取。

依赖：
    pip install cnlunar            # 农历/宜忌/节气（纯 Python）
    高德开放平台免费 key（https://lbs.amap.com/ 免费注册）用于 IP 定位 + 天气

运行：
    AMAP_KEY=你的key PORT=8818 python3 scripts/home_info_server.py

接口契约（设备端按此解析）：
    GET /                       首次：无参数，服务端按来源 IP 定位城市
    GET /?adcode=330100         之后：设备携带缓存的 adcode（防 IP 漂移/局域网部署）
    响应 200:
    {
      "code": 0,                          # 0=成功；非 0 设备端沿用缓存数据
      "city": "杭州",
      "adcode": "330100",
      "weather": {"cond": "多云", "temp": 18},
      "almanac": {"lunar": "农历七月初三", "year": "乙巳蛇年", "term": "寒露",
                  "suit": "出行 纳财", "avoid": "动土 词讼"}
    }
    所有字段可缺省，设备端按缺省容错拼装显示文本。

部署注意：
    - 若服务端经反代（nginx 等）部署，请在反代里传递 X-Forwarded-For，
      否则 IP 定位拿到的是反代出口 IP。
    - 天气/定位结果内存缓存 10 分钟，避免触碰高德免费配额限制。
"""

import datetime
import json
import os
import time
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

AMAP_KEY = os.environ.get("AMAP_KEY", "")
PORT = int(os.environ.get("PORT", "8818"))
CACHE_TTL = 600  # 高德结果缓存秒数

try:
    import cnlunar  # pip install cnlunar
except ImportError:
    cnlunar = None

# 高德 IP 定位 errcode 与天气 status 之外的所有缓存：adcode -> (时间戳, 数据)
_weather_cache = {}
_geo_cache = {}

DIZHI_SHENGXIAO = {  # 地支 -> 生肖（由干支纪年地支推导，避免依赖第三方库字段）
    "子": "鼠", "丑": "牛", "寅": "虎", "卯": "兔", "辰": "龙", "巳": "蛇",
    "午": "马", "未": "羊", "申": "猴", "酉": "鸡", "戌": "狗", "亥": "猪",
}


def http_get_json(url, timeout=8):
    with urllib.request.urlopen(url, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def locate_by_ip(client_ip):
    """高德 IP 定位：返回 (adcode, city)；失败返回 (None, None)。"""
    key = client_ip or ""
    now = time.time()
    hit = _geo_cache.get(key)
    if hit and now - hit[0] < CACHE_TTL:
        return hit[1], hit[2]
    result = (None, None)
    if AMAP_KEY and key:
        try:
            data = http_get_json("https://restapi.amap.com/v3/ip?key=%s&ip=%s"
                                 % (AMAP_KEY, urllib.parse.quote(key)))
            if data.get("adcode"):
                city = data.get("city") or ""
                if isinstance(city, list):  # 高德部分响应 city 为空数组
                    city = ""
                result = (data["adcode"], city)
        except Exception as exc:  # 网络/配额问题：降级为无城市
            print("locate_by_ip failed:", exc)
    _geo_cache[key] = (now, result[0], result[1])
    return result


def fetch_weather(adcode):
    """高德实况天气：返回 (天气现象, 摄氏温度) 或 (None, None)。"""
    now = time.time()
    hit = _weather_cache.get(adcode)
    if hit and now - hit[0] < CACHE_TTL:
        return hit[1], hit[2]
    result = (None, None)
    if AMAP_KEY:
        try:
            data = http_get_json("https://restapi.amap.com/v3/weather/weatherInfo"
                                 "?key=%s&city=%s&extensions=base" % (AMAP_KEY, adcode))
            lives = data.get("lives") or []
            if data.get("status") == "1" and lives:
                result = (lives[0].get("weather") or None, lives[0].get("temperature") or None)
        except Exception as exc:
            print("fetch_weather failed:", exc)
    _weather_cache[adcode] = (now, result[0], result[1])
    return result


def build_almanac():
    """cnlunar 农历/宜忌/节气。未安装 cnlunar 时返回 None（设备端容错跳过）。"""
    if cnlunar is None:
        return None
    today = cnlunar.Lunar(datetime.datetime.now(), godType="8char")
    ganzhi = getattr(today, "year8Char", "") or ""       # 如 乙巳
    shengxiao = DIZHI_SHENGXIAO.get(ganzhi[-1:], "") if ganzhi else ""
    term = getattr(today, "todaySolarTerms", "") or ""
    suit = " ".join((getattr(today, "todayGoodThing", None) or [])[:4])
    avoid = " ".join((getattr(today, "todayBadThing", None) or [])[:4])
    return {
        "lunar": "农历%s%s" % (today.lunarMonthCn, today.lunarDayCn),
        "year": ganzhi + shengxiao,
        "term": term if term and term != "无" else "",
        "suit": suit,
        "avoid": avoid,
    }


class Handler(BaseHTTPRequestHandler):
    def _client_ip(self):
        forwarded = self.headers.get("X-Forwarded-For")
        if forwarded:
            return forwarded.split(",")[0].strip()
        return self.client_address[0]

    def do_GET(self):
        query = urllib.parse.urlparse(self.path).query
        params = urllib.parse.parse_qs(query)
        adcode = (params.get("adcode") or [""])[0].strip()
        city = (params.get("city") or [""])[0].strip()

        if not adcode:
            adcode, located_city = locate_by_ip(self._client_ip())
            city = city or located_city or ""
        if not adcode:
            self._reply({"code": 1, "msg": "locate failed: no adcode"})
            return

        if not city:
            city = ""  # 定位缺失城市名时，设备端仅显示天气
        cond, temp = fetch_weather(adcode)
        payload = {
            "code": 0,
            "city": city,
            "adcode": adcode,
            "weather": ({"cond": cond, "temp": int(temp)} if cond and temp is not None else None),
            "almanac": build_almanac(),
        }
        self._reply(payload)

    def _reply(self, payload):
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):  # 静默默认访问日志
        pass


if __name__ == "__main__":
    if not AMAP_KEY:
        print("警告：未设置 AMAP_KEY，IP 定位与天气将不可用（仅农历黄历生效）")
    server = ThreadingHTTPServer(("0.0.0.0", PORT), Handler)
    print("home info server listening on :%d" % PORT)
    server.serve_forever()
