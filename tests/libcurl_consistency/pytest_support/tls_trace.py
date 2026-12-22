"""由测试客户端的原始 libcurl trace 解释四条路径；不参与产品运行时。"""

from __future__ import annotations

import re


def isolate_tls_environment(monkeypatch) -> None:
    """只隔离 TLS 专题进程环境；不改变产品默认代理路径。"""
    for key in ("http_proxy", "https_proxy", "all_proxy", "no_proxy",
                "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "NO_PROXY"):
        monkeypatch.delenv(key, raising=False)
    monkeypatch.setenv("QCURL_LC_TLS_TRACE", "1")


def _stage(applicable: bool) -> dict:
    return {"state": "unknown" if applicable else "not_applicable", "outcome": None,
            "source": [], "certificate_verified": None, "http_code": None,
            "version": None, "cipher": None}


def _observe(stage: dict, index: int, outcome: str) -> None:
    stage.update(state="observed", outcome=outcome)
    source = f"client.trace[{index}]"
    if source not in stage["source"]:
        stage["source"].append(source)


def _tls_line(stage: dict, text: str, index: int) -> None:
    text = text.strip()
    lower = text.lower()
    if lower.startswith("ssl: public key does not match pinned public key"):
        _observe(stage, index, "pin_rejected")
    elif lower == "ssl certificate verification failed, continuing anyway!":
        # 只记本端校验事实，不把继续传输等同于握手成功，也不覆盖先前握手原文。
        stage["certificate_verified"] = False
        stage["source"].append(f"client.trace[{index}]")
    elif (lower == "ssl certificate verification failed"
          or lower.startswith(("ssl certificate problem:", "ssl certificate openssl verify result:"))):
        _observe(stage, index, "certificate_rejected")
        stage["certificate_verified"] = False
    elif lower == "ssl certificate verified via openssl.":
        stage["certificate_verified"] = True
        stage["source"].append(f"client.trace[{index}]")
    elif lower.startswith("ssl connection using "):
        connection = re.fullmatch(
            r"SSL connection using (TLSv1(?:\.[0-3])?) / ([A-Za-z0-9_-]{1,128})(?: / .*)?", text
        )
        if connection:
            _observe(stage, index, "established")
            stage["version"], stage["cipher"] = connection.groups()
    elif lower.startswith(("failed setting cipher list:", "could not load pem client certificate",
                           "unable to set private key file:")):
        _observe(stage, index, "configuration_rejected")
    elif lower.startswith(("tls connect error:", "openssl ssl_read:", "openssl ssl_write:")):
        outcome = stage["outcome"] if stage["outcome"] in {"certificate_rejected", "pin_rejected"} else "failed"
        _observe(stage, index, outcome)
    elif (re.match(r"TLSv1(?:\.[0-3])? \((?:IN|OUT)\), TLS handshake,", text)
          and stage["state"] == "unknown"):
        _observe(stage, index, "started")


def _unreached(stages: dict, complete: bool) -> None:
    if not complete:
        return
    # 只有本端已证实的前序拒绝能证明后段未发生；服务端窗口不进入本分支。
    prior = None
    for name in ("proxy_tls", "connect", "origin_tls", "origin_http"):
        stage = stages[name]
        if stage["state"] == "not_applicable":
            continue
        if prior is not None and stage["state"] == "unknown":
            stage.update(state="not_observed", source=[*prior, "client.complete"])
        if stage["outcome"] in {"certificate_rejected", "pin_rejected", "configuration_rejected", "failed", "rejected"}:
            prior = stage["source"]


def client_tls_stages(client: dict) -> dict:
    """阶段来源只含该端 trace；路由只决定适用性，缺来源保留 null。"""
    route = client["route"]
    stages = {"proxy_tls": _stage(route["proxy_scheme"] == "https"),
              "connect": _stage(route["tunnel"]),
              "origin_tls": _stage(route["origin_scheme"] == "https"),
              "origin_http": _stage(True)}
    connected, pending_connect, http_sent = False, False, False
    for index, row in enumerate(client["trace"]):
        text, kind = row["text"], row["kind"]
        if kind == "header_out":
            if text.startswith("CONNECT ") and route["tunnel"]:
                _observe(stages["connect"], index, "sent")
                pending_connect = True
            elif not text.startswith("CONNECT "):
                _observe(stages["origin_http"], index, "sent")
                http_sent = True
        elif kind == "header_in":
            status = re.match(r"HTTP/\S+\s+(\d{3})(?:\s|$)", text)
            if not status:
                continue
            code = int(status[1])
            name = "connect" if pending_connect else "origin_http"
            if name == "origin_http" and not http_sent:
                continue
            outcome = ("established" if code == 200 else "rejected") if pending_connect else "response"
            _observe(stages[name], index, outcome)
            stages[name]["http_code"] = code
            if pending_connect:
                connected = code == 200
                pending_connect = False
        elif kind == "text":
            name = "proxy_tls" if route["proxy_scheme"] == "https" and not connected else "origin_tls"
            if stages[name]["state"] == "not_applicable":
                continue
            if name == "origin_tls" and route["tunnel"] and not connected:
                continue
            # CONNECT 后存在两层 TLS；无层标识的读写错误只保留原文，不能归给内层。
            if (route["proxy_scheme"] == "https" and connected
                    and text.strip().lower().startswith(("openssl ssl_read:", "openssl ssl_write:"))):
                continue
            _tls_line(stages[name], text, index)
    _unreached(stages, client.get("complete") is True)
    return stages


