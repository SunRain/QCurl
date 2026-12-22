"""501 重试只比较真实客户端可见结果，服务端中间字节不冒充客户端公开读取。"""

from __future__ import annotations

from .compare_shared import compare_list_dict


def retry_501_violations(payload: dict, *, required=False) -> list[str]:
    """分别核服务端序列、native 实收及 QCurl 未公开的首段。"""
    if not required and "server_responses" not in payload and "client_attempts" not in payload:
        return []
    server, client = payload.get("server_responses"), payload.get("client_attempts")
    if not isinstance(server, list) or len(server) != 2:
        return ["501 server_responses must contain two actual attempts"]
    if not isinstance(client, list) or len(client) != 2:
        return ["501 client_attempts must contain two observations"]
    diffs = []
    for attempt, (sent, received) in enumerate(zip(server, client), 1):
        if not isinstance(sent, dict) or not isinstance(received, dict):
            return ["501 attempt is not an object"]
        if sent.get("status") != 501 or type(sent.get("body_len")) is not int:
            diffs.append(f"501 server attempt {attempt} invalid")
        if received.get("attempt") != attempt:
            diffs.append("501 client attempt order invalid")
        for key in ("source", "body_len", "body_sha256"):
            if key not in received:
                diffs.append(f"501 client attempt {attempt} missing nullable key {key}")
        if payload.get("runner") == "qcurl" and attempt == 1:
            if any(received.get(key) is not None for key in ("source", "body_len", "body_sha256")):
                diffs.append("501 QCurl first client body must stay unknown")
        else:
            if not isinstance(received.get("source"), str) or not received["source"]:
                diffs.append(f"501 client attempt {attempt} lacks actual file source")
            for key in ("body_len", "body_sha256"):
                if received.get(key) != sent.get(key):
                    diffs.append(f"501 attempt {attempt} client/server {key} contradicts")
    if server[0].get("body_sha256") == server[1].get("body_sha256"):
        diffs.append("501 server attempts must have distinct bodies")
    for key in ("body_len", "body_sha256"):
        if payload.get("response", {}).get(key) != client[-1].get(key):
            diffs.append(f"501 final response {key} contradicts actual client attempt 2")
    if "responses" in payload:
        diffs.append("501 server attempts must not be presented as public client responses")
    return diffs


def compare_retry_501(base: dict, qcurl: dict, *, required=False) -> list[str]:
    """保留不可比的客户端首段 unknown，仅核服务端两段和客户端末段。"""
    diffs = [f"{side} {reason}" for side, payload in (("baseline", base), ("qcurl", qcurl))
             for reason in retry_501_violations(payload, required=required)]
    left, right = base.get("server_responses"), qcurl.get("server_responses")
    if not diffs and isinstance(left, list) and isinstance(right, list):
        diffs.extend(compare_list_dict(left, right,
                                       ["status", "http_version", "headers", "body_len", "body_sha256"],
                                       "server_responses"))
    return diffs
