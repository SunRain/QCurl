"""Qt runner 诊断 JSON 的值与单位校验。"""

from __future__ import annotations


def qcurl_diagnostic_violations(diagnostic: object) -> list[str]:
    """区分缺键、空值与真实零，不用转换或默认值掩盖来源。"""
    if not isinstance(diagnostic, dict):
        return ["diagnostics must be an object"]
    nullable = {"curlcode", "final_response_retry_after_ms", "libcurl_retry_after_seconds", "stage"}
    diffs = []
    for key in ("curlcode", "http_code", "network_error", "stage",
                "final_response_retry_after_ms", "libcurl_retry_after_seconds"):
        if key not in diagnostic:
            diffs.append(f"diagnostics.{key} missing")
            continue
        value = diagnostic[key]
        if key == "stage":
            valid = value is None or (isinstance(value, str) and bool(value))
        else:
            valid = (key in nullable and value is None) or (type(value) is int and value >= 0)
        if not valid:
            diffs.append(f"diagnostics.{key} invalid: {value!r}")
    transfers = diagnostic.get("transfers")
    if transfers is not None:
        if not isinstance(transfers, list) or not transfers:
            diffs.append("diagnostics.transfers missing or invalid")
        else:
            for transfer in transfers:
                diffs.extend(qcurl_diagnostic_violations(transfer))
    return diffs


def native_diagnostic_violations(diagnostic: object) -> list[str]:
    """原生 RA 来自 getinfo，查询失败为空，不能从 QCurl 最终响应值推导。"""
    if not isinstance(diagnostic, dict):
        return ["native_diagnostic must be an object"]
    diffs = []
    for key in ("curlcode", "http_code", "libcurl_retry_after_seconds", "retry_after_query_code"):
        if key not in diagnostic:
            diffs.append(f"native_diagnostic.{key} missing")
        elif diagnostic[key] is not None and (type(diagnostic[key]) is not int or diagnostic[key] < 0):
            diffs.append(f"native_diagnostic.{key} invalid")
    if not diffs:
        actual = diagnostic["libcurl_retry_after_seconds"]
        query = diagnostic["retry_after_query_code"]
        if (query == 0) != (actual is not None):
            diffs.append("native_diagnostic Retry-After value contradicts getinfo result")
        if diagnostic["curlcode"] is None and any(diagnostic[key] is not None for key in
                                               ("http_code", "retry_after_query_code", "libcurl_retry_after_seconds")):
            diffs.append("native_diagnostic has queried values without actual completion")
    return diffs
