/**
 * @file tst_QCNetworkError.cpp
 * @brief QCNetworkError 单元测试
 */

#include "QCNetworkError.h"

#include <QCoreApplication>
#include <QLocale>
#include <QScopeGuard>
#include <QTranslator>
#include <QtTest/QtTest>

#include <curl/curl.h>
#include <limits>

using namespace QCurl;

namespace {

class ChineseDiagnosticsTranslator : public QTranslator
{
public:
    bool isEmpty() const override { return false; }

    QString translate(const char *, const char *, const char *, int) const override
    {
        return QStringLiteral("调用方中文翻译");
    }
};

} // namespace

class TestQCNetworkError : public QObject
{
    Q_OBJECT

public:
    TestQCNetworkError() = default;

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    // 枚举测试
    void testNoError();
    void testHttpErrors();
    void testCurlErrors();

    // 转换函数测试
    void testFromCurlCode();
    void invalidCurlCodes_data();
    void invalidCurlCodes();
    void testFromHttpCode();

    // 工具函数测试
    void testIsHttpError();
    void testIsCurlError();
    void testErrorString();
    void testFixedEnglishDiagnostics_data();
    void testFixedEnglishDiagnostics();

private:
    Q_DISABLE_COPY_MOVE(TestQCNetworkError)
};

void TestQCNetworkError::initTestCase()
{
    qDebug() << "初始化 QCNetworkError 测试套件";
}

void TestQCNetworkError::cleanupTestCase()
{
    qDebug() << "清理 QCNetworkError 测试套件";
}

void TestQCNetworkError::testNoError()
{
    NetworkError error = NetworkError::NoError;
    QCOMPARE(static_cast<int>(error), 0);
    QVERIFY(!isHttpError(error));
    QVERIFY(!isCurlError(error));

    QCOMPARE(static_cast<int>(NetworkError::RedirectNotFollowed), 206);
    QCOMPARE(errorString(NetworkError::RedirectNotFollowed),
             QStringLiteral("Download job did not follow the HTTP redirect"));
    QVERIFY(!isHttpError(NetworkError::RedirectNotFollowed));
    QVERIFY(!isCurlError(NetworkError::RedirectNotFollowed));
    QCOMPARE(fromHttpCode(302), NetworkError::NoError);
}

void TestQCNetworkError::testHttpErrors()
{
    // 测试常见 HTTP 错误码
    QCOMPARE(static_cast<int>(NetworkError::HttpBadRequest), 400);
    QCOMPARE(static_cast<int>(NetworkError::HttpUnauthorized), 401);
    QCOMPARE(static_cast<int>(NetworkError::HttpForbidden), 403);
    QCOMPARE(static_cast<int>(NetworkError::HttpNotFound), 404);
    QCOMPARE(static_cast<int>(NetworkError::HttpInternalServerError), 500);

    // 测试 isHttpError()
    QVERIFY(isHttpError(NetworkError::HttpNotFound));
    QVERIFY(isHttpError(NetworkError::HttpInternalServerError));
}

void TestQCNetworkError::testCurlErrors()
{
    // 测试常见 curl 错误码
    NetworkError connectionError = fromCurlCode(CURLE_COULDNT_CONNECT);
    NetworkError timeoutError    = fromCurlCode(CURLE_OPERATION_TIMEDOUT);

    QVERIFY(isCurlError(connectionError));
    QVERIFY(isCurlError(timeoutError));
    QVERIFY(!isHttpError(connectionError));
}

void TestQCNetworkError::testFromCurlCode()
{
    // 测试 CURLE_OK
    NetworkError noError = fromCurlCode(CURLE_OK);
    QCOMPARE(noError, NetworkError::NoError);

    // 测试常见 curl 错误
    NetworkError connError = fromCurlCode(CURLE_COULDNT_CONNECT);
    QVERIFY(connError != NetworkError::NoError);
    QVERIFY(isCurlError(connError));
}

void TestQCNetworkError::invalidCurlCodes_data()
{
    QTest::addColumn<int>("code");
    QTest::addColumn<int>("expected");
    constexpr int maximum = std::numeric_limits<int>::max();
    constexpr int base    = static_cast<int>(NetworkError::CurlErrorBase);
    constexpr int unknown = static_cast<int>(NetworkError::Unknown);
    QTest::newRow("negative") << -1 << unknown;
    QTest::newRow("minimum") << std::numeric_limits<int>::min() << unknown;
    QTest::newRow("last-representable") << (maximum - base) << maximum;
    QTest::newRow("first-overflow") << (maximum - base + 1) << unknown;
    QTest::newRow("maximum") << maximum << unknown;
}

void TestQCNetworkError::invalidCurlCodes()
{
    QFETCH(int, code);
    QFETCH(int, expected);
    QCOMPARE(static_cast<int>(fromCurlCode(code)), expected);
}

void TestQCNetworkError::testFromHttpCode()
{
    // 测试有效 HTTP 错误码
    NetworkError error404 = fromHttpCode(404);
    QCOMPARE(error404, NetworkError::HttpNotFound);

    NetworkError error500 = fromHttpCode(500);
    QCOMPARE(error500, NetworkError::HttpInternalServerError);

    // 测试无效 HTTP 码（成功码应返回 NoError）
    NetworkError error200 = fromHttpCode(200);
    QCOMPARE(error200, NetworkError::NoError);
    QCOMPARE(fromHttpCode(599), static_cast<NetworkError>(599));
    QCOMPARE(fromHttpCode(600), NetworkError::Unknown);
    QCOMPARE(fromHttpCode(999), NetworkError::Unknown);
}

void TestQCNetworkError::testIsHttpError()
{
    QVERIFY(isHttpError(NetworkError::HttpNotFound));
    QVERIFY(isHttpError(NetworkError::HttpForbidden));
    QVERIFY(!isHttpError(NetworkError::NoError));
    QVERIFY(!isHttpError(fromCurlCode(CURLE_COULDNT_CONNECT)));
}

void TestQCNetworkError::testIsCurlError()
{
    NetworkError curlError = fromCurlCode(CURLE_OPERATION_TIMEDOUT);
    QVERIFY(isCurlError(curlError));
    QVERIFY(!isCurlError(NetworkError::NoError));
    QVERIFY(!isCurlError(NetworkError::HttpNotFound));
}

void TestQCNetworkError::testErrorString()
{
    // 测试 NoError
    QString noErrorStr = errorString(NetworkError::NoError);
    QCOMPARE(noErrorStr, QStringLiteral("No error"));

    // 测试 HTTP 错误
    QString error404Str = errorString(NetworkError::HttpNotFound);
    QCOMPARE(error404Str, QStringLiteral("HTTP 404: Not Found"));

    // 测试 curl 错误
    NetworkError connError = fromCurlCode(CURLE_COULDNT_CONNECT);
    QString connErrorStr   = errorString(connError);
    QCOMPARE(connErrorStr, QStringLiteral("Connection refused"));
}

void TestQCNetworkError::testFixedEnglishDiagnostics_data()
{
    QTest::addColumn<QString>("localeName");
    QTest::newRow("default-c") << QStringLiteral("C");
    QTest::newRow("chinese") << QStringLiteral("zh_CN");
}

void TestQCNetworkError::testFixedEnglishDiagnostics()
{
    QFETCH(QString, localeName);
    const QLocale previousLocale;
    const auto restoreLocale = qScopeGuard([&]() { QLocale::setDefault(previousLocale); });
    QLocale::setDefault(QLocale(localeName));
    ChineseDiagnosticsTranslator translator;
    QVERIFY(QCoreApplication::installTranslator(&translator));
    const auto removeTranslator = qScopeGuard(
        [&]() { QCoreApplication::removeTranslator(&translator); });
    QCOMPARE(QCoreApplication::translate("QCNetworkError", "translation probe"),
             QStringLiteral("调用方中文翻译"));

    QCOMPARE(errorString(NetworkError::NoError), QStringLiteral("No error"));
    QCOMPARE(errorString(NetworkError::HttpNotFound), QStringLiteral("HTTP 404: Not Found"));
    QCOMPARE(errorString(static_cast<NetworkError>(599)), QStringLiteral("HTTP 599 error"));
    QCOMPARE(errorString(NetworkError::OperationCancelled), QStringLiteral("Operation cancelled"));
    QCOMPARE(errorString(NetworkError::Unknown), QStringLiteral("Unknown error"));
    QCOMPARE(errorString(static_cast<NetworkError>(-1)), QStringLiteral("Unknown error (-1)"));
    QCOMPARE(errorString(fromCurlCode(CURLE_SEND_ERROR)),
             QString::fromUtf8(curl_easy_strerror(CURLE_SEND_ERROR)));
}

QTEST_MAIN(TestQCNetworkError)
#include "tst_QCNetworkError.moc"
