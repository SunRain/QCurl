"""TLS 测试工件的本端证据校验与成对比较。"""

from __future__ import annotations

from .tls_trace import client_tls_stages


def _client_violations(client: object, runner: object) -> list[str]:
    if not isinstance(client, dict):
        return ["observed.tls.client missing or invalid"]
    route, trace = client.get("route"), client.get("trace")
    if not isinstance(route, dict):
        return ["observed.tls.client.route missing"]
    if (route.get("origin_scheme") not in {"http", "https"}
            or route.get("proxy_scheme") not in {"", "http", "https"}
            or type(route.get("tunnel")) is not bool):
        return ["observed.tls.client.route invalid"]
    if route["tunnel"] and not route["proxy_scheme"]:
        return ["observed.tls.client.route tunnel without proxy"]
    if not isinstance(trace, list) or any(
        not isinstance(row, dict) or row.get("kind") not in {"text", "header_in", "header_out"}
        or not isinstance(row.get("text"), str) for row in trace
    ):
        return ["observed.tls.client.trace missing or invalid"]
    expected_source = {"libcurl": "native.primary_easy.debug_callback",
                       "qcurl": "qcurl.reply.primary_easy.debug_callback"}.get(runner)
    if expected_source is None or any(row.get("source") != expected_source for row in trace):
        return ["observed.tls.client.trace source missing or belongs to another client"]
    if client.get("complete") is not True:
        return ["observed.tls.client.complete missing or false"]
    return []


def _server_violations(servers: object) -> list[str]:
    if not isinstance(servers, dict) or not servers:
        return ["observed.tls.servers missing or invalid"]
    diffs = []
    for role, server in servers.items():
        if role not in {"origin", "proxy"} or not isinstance(server, dict):
            diffs.append("observed.tls.servers role invalid")
            continue
        if server.get("complete") is not True:
            diffs.append(f"observed.tls.servers.{role}.complete missing or false")
        for name in ("requests", "connect_events"):
            rows = server.get(name)
            if not isinstance(rows, list) or any(not isinstance(row, dict) for row in rows):
                diffs.append(f"observed.tls.servers.{role}.{name} missing or invalid")
        events = server.get("tls_events")
        if "tls_events" not in server or (events is not None and not isinstance(events, list)):
            diffs.append(f"observed.tls.servers.{role}.tls_events missing or invalid")
            continue
        states = {}
        for event in events or []:
            if not isinstance(event, dict):
                diffs.append(f"observed.tls.servers.{role}.tls_events invalid item")
                continue
            if event.get("role") != ("origin" if role == "origin" else "https_proxy"):
                diffs.append(f"observed.tls.servers.{role} event role contradicts endpoint")
            connection, name = event.get("connection"), event.get("event")
            prior = states.setdefault(connection, [])
            if name in {"tls_ok", "tls_failed"} and "tls_start" not in prior:
                diffs.append(f"observed.tls.servers.{role} terminal without tls_start")
            prior.append(name)
    return diffs


def _cross_endpoint_violations(tls: dict, stages: dict, diagnostic: dict) -> list[str]:
    diffs, servers = [], tls["servers"]
    route = tls["client"]["route"]
    for role in ("origin", "proxy") if route["proxy_scheme"] else ("origin",):
        if role not in servers:
            diffs.append(f"observed.tls.servers.{role} missing independent endpoint")
    http = stages["origin_http"]
    if http["outcome"] == "response":
        if http["http_code"] != diagnostic.get("http_code"):
            diffs.append("client origin HTTP status contradicts actual diagnostic")
        origin = servers.get("origin")
        if origin is not None:
            requests = origin["requests"]
            if not requests or requests[-1].get("status") != http["http_code"]:
                diffs.append("client origin HTTP response contradicts origin request log")
    proxy = servers.get("proxy")
    connect = stages["connect"]
    if proxy is not None and connect["outcome"] in {"established", "rejected"}:
        codes = [row.get("status") for row in proxy["connect_events"]]
        if not codes or codes[-1] != connect["http_code"]:
            diffs.append("client CONNECT result contradicts proxy response log")
    for name, role in (("proxy_tls", "proxy"), ("origin_tls", "origin")):
        stage, server = stages[name], servers.get(role)
        if server is None:
            continue
        events = server["tls_events"] or []
        # 客户端证书拒绝并不否定服务器已完成握手；只核对双方实际成功的协议参数。
        successes = [row for row in events if row["event"] == "tls_ok"]
        if stage["outcome"] == "established" and successes:
            for key in ("version", "cipher"):
                if stage[key] is not None and successes[-1].get(key) != stage[key]:
                    diffs.append(f"client {name}.{key} contradicts {role} TLS log")
        if http["outcome"] == "response" and stage["state"] == "observed" and not successes:
            diffs.append(f"client HTTP response without {role} TLS success evidence")
    return diffs


def tls_observation_violations(payload: dict, *, required_stages: tuple | list = ()) -> list[str]:
    """复算派生字段并核独立端点；单侧篡改不能借另侧或标签补齐。"""
    observed, derived = payload.get("observed", {}), payload.get("derived", {})
    tls = observed.get("tls") if isinstance(observed, dict) else None
    if tls is None and not required_stages and not any(
        key in derived for key in ("tls_stages", "tls_stage")
    ):
        return []
    if not isinstance(tls, dict):
        return ["observed.tls missing or invalid"]
    diffs = _client_violations(tls.get("client"), payload.get("runner"))
    diffs.extend(_server_violations(tls.get("servers")))
    if diffs:
        return diffs
    stages = client_tls_stages(tls["client"])
    diagnostic = tls.get("diagnostic")
    if not isinstance(diagnostic, dict):
        return ["observed.tls.diagnostic missing"]
    for key in ("curlcode", "http_code", "network_error", "stage"):
        if key not in diagnostic:
            diffs.append(f"observed.tls.diagnostic.{key} missing")
        error = observed.get("error")
        if isinstance(error, dict) and diagnostic.get(key) != error.get(key):
            diffs.append(f"observed.tls.diagnostic.{key} contradicts observed.error")
    if derived.get("tls_stages") != stages:
        diffs.append("derived.tls_stages contradicts independent client trace")
    if "tls_stage" in derived:
        diffs.append("derived.tls_stage must not collapse independent TLS endpoints")
    for name in required_stages:
        if name not in stages or stages[name]["state"] == "unknown":
            diffs.append(f"required TLS stage {name} is unknown")
    diffs.extend(_cross_endpoint_violations(tls, stages, diagnostic))
    return diffs


def mtls_rejection_violations(payload: dict) -> list[str]:
    """只对缺客户端证书数据行允许实际 55/56，原值与证据原样保留。"""
    tls = payload.get("observed", {}).get("tls", {})
    diagnostic = payload.get("observed", {}).get("error", {})
    origin = tls.get("servers", {}).get("origin", {})
    if diagnostic.get("curlcode") not in {55, 56} or diagnostic.get("http_code") != 0:
        return ["mTLS missing certificate requires actual 55/56 and HTTP 0"]
    if payload.get("runner") == "qcurl" and diagnostic.get("network_error") != 1000 + diagnostic["curlcode"]:
        return ["mTLS high-level error contradicts actual send/receive failure"]
    rejected = any(row.get("event") == "tls_failed"
                   and row.get("ssl_reason") == "PEER_DID_NOT_RETURN_A_CERTIFICATE"
                   for row in origin.get("tls_events", []))
    trace = tls.get("client", {}).get("trace", [])
    if not rejected or origin.get("requests") != [] or not trace:
        return ["mTLS rejection lacks independent client/server evidence"]
    diffs = tls_observation_violations(payload, required_stages=("origin_tls",))
    if payload.get("derived", {}).get("error", {}).get("kind") != "tls":
        diffs.append("mTLS rejection requires TLS error classification")
    return diffs


def compare_tls_evidence(base: dict, qcurl: dict, *, required_stages=(), mtls=False) -> list[str]:
    """比较可证明的结果，不把跨进程原始事件序号或时刻要求相等。"""
    diffs = []
    for side, payload in (("baseline", base), ("qcurl", qcurl)):
        diffs.extend(f"{side} {reason}" for reason in
                     tls_observation_violations(payload, required_stages=required_stages))
    left = base.get("derived", {}).get("tls_stages")
    right = qcurl.get("derived", {}).get("tls_stages")
    if not diffs and isinstance(left, dict) and isinstance(right, dict):
        for name in ("proxy_tls", "connect", "origin_tls", "origin_http"):
            fields = ("state", "outcome", "certificate_verified", "http_code", "version", "cipher")
            if mtls and name in {"origin_tls", "origin_http"}:
                continue
            for key in fields:
                if left[name][key] != right[name][key]:
                    diffs.append(f"TLS {name}.{key} differs between clients")
    return diffs
