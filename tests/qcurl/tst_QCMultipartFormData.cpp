/**
 * @file tst_QCMultipartFormData.cpp
 * @brief QCMultipartFormData 类单元测试
 *
 * 测试 QCMultipartFormData 的所有公共 API，包括：
 * - 基础功能（构造、清空、计数）
 * - 文本字段（添加、编码）
 * - 文件字段（内存、路径快照）
 * - 编码输出（toByteArray、contentType、boundary）
 * - 边界情况（空表单、特殊字符、大文件）
 */

#include <QBuffer>
#include <QCMultipartFormData.h>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QtTest/QtTest>

#include <atomic>
#include <future>

#ifdef Q_OS_UNIX
#include <csignal>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace QCurl;

class TestQCMultipartFormData : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    // ========== 基础功能测试 ==========
    void testConstructor();
    void testClear();
    void testFieldCount();

    // ========== 文本字段测试 ==========
    void testAddTextField();
    void testAddMultipleTextFields();
    void testTextFieldEncoding();
    void testHeaderParametersEscapeUnsafeCharacters();

    // ========== 文件字段测试 ==========
    void testAddFileFieldFromByteArray();
    void testFileFieldEncoding();
    void testMultipleFileFields();
    void testAddFileFieldFromPath();
    void testAddFileFieldInvalidPath();
    void testMimeTypeDetection();

    // ========== 文件快照语义测试 ==========
    void testPathFieldProducesOwningSnapshot();
    void testSizeMatchesEncodedBodyForFileSnapshotFields();

    // ========== 编码输出测试 ==========
    void testToByteArray();
    void testContentType();
    void testBoundary();
    void testCustomBoundary();
    void concurrentCopies();
    void boundaryGrammar_data();
    void boundaryGrammar();
    void fileReadFailureIsTransactional();
    void testSize_data();
    void testSize();
#ifdef Q_OS_UNIX
    void sizeDoesNotReadFilePayload();
#endif

    // ========== 边界情况测试 ==========
    void testEmptyFormData();
    void testSpecialCharactersInFields();
    void testLargeFileField();

private:
    QString m_tempDir;
};

// ============================================================================
// 测试套件初始化和清理
// ============================================================================

void TestQCMultipartFormData::initTestCase()
{
    m_tempDir = QDir::tempPath() + "/qcurl_test_multipart";
    QDir().mkpath(m_tempDir);
}

void TestQCMultipartFormData::cleanupTestCase()
{
    // 清理临时目录
    QDir dir(m_tempDir);
    dir.removeRecursively();
}

// ============================================================================
// 基础功能测试
// ============================================================================

void TestQCMultipartFormData::concurrentCopies()
{
    QCMultipartFormData original;
    original.addTextField("name", "value");
    original.addFileField("file",
                          "payload.bin",
                          QByteArray(65536, 'p'),
                          QStringLiteral("application/octet-stream"));
    QCMultipartFormData copy = original;
    std::atomic<int> ready{0};
    auto encode = [&ready](const QCMultipartFormData &value) {
        ++ready;
        while (ready.load() != 2)
            std::this_thread::yield();
        QByteArray result;
        for (int i = 0; i < 100; ++i)
            result = value.toByteArray();
        return result;
    };
    auto first  = std::async(std::launch::async, [&] { return encode(original); });
    auto second = std::async(std::launch::async, [&] { return encode(copy); });
    QCOMPARE(first.get(), second.get());
    const auto saved = original.toByteArray();
    QVERIFY(saved.contains(QByteArray(65536, 'p')));
    copy.addTextField("other", "changed");
    QCOMPARE(original.toByteArray(), saved);
    QVERIFY(copy.toByteArray().contains("changed"));
}

void TestQCMultipartFormData::boundaryGrammar_data()
{
    QTest::addColumn<QString>("boundary");
    QTest::addColumn<bool>("valid");
    QTest::addColumn<bool>("quoted");
    QTest::newRow("parameter-injection") << QString("abc;foo=bar") << false << false;
    QTest::newRow("too-long") << QString(71, 'a') << false << false;
    QTest::newRow("maximum") << QString(70, 'a') << true << false;
    QTest::newRow("quoted") << QString("abc:def") << true << true;
    QTest::newRow("non-ascii") << QString::fromUtf8("边界") << false << false;
    QTest::newRow("space") << QString("abc def") << false << false;
}

void TestQCMultipartFormData::boundaryGrammar()
{
    QFETCH(QString, boundary);
    QFETCH(bool, valid);
    QFETCH(bool, quoted);
    QCMultipartFormData form;
    const auto previous = form.boundary();
    QCOMPARE(form.setBoundary(boundary), valid);
    QCOMPARE(form.boundary(), valid ? boundary : previous);
    if (valid) {
        const auto parameter = form.contentType().section("boundary=", 1);
        QCOMPARE(parameter, quoted ? '"' + boundary + '"' : boundary);
        QCOMPARE(form.toByteArray(), "--" + boundary.toLatin1() + "--\r\n");
    }
}

void TestQCMultipartFormData::fileReadFailureIsTransactional()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QCMultipartFormData form;
    form.addTextField("existing", "value");
    const auto before = form.toByteArray();
    QVERIFY(!form.addFileField("directory", dir.path()));
    QCOMPARE(form.toByteArray(), before);
    QTemporaryFile file;
    QVERIFY(file.open());
    QVERIFY(form.addFileField("empty", file.fileName()));
    QCOMPARE(form.fieldCount(), 2);
    QCOMPARE(file.write("partial"), 7);
    QVERIFY(file.flush());
    const auto withEmpty = form.toByteArray();
    qputenv("QCURL_TEST_MULTIPART_READ_FAILURE", "1");
    const auto reset = qScopeGuard([] { qunsetenv("QCURL_TEST_MULTIPART_READ_FAILURE"); });
    QVERIFY(!form.addFileField("partial", file.fileName()));
    QCOMPARE(form.toByteArray(), withEmpty);
}

void TestQCMultipartFormData::testConstructor()
{
    QCMultipartFormData form;

    // 验证 boundary 已生成
    QVERIFY(!form.boundary().isEmpty());
    QVERIFY(form.boundary().startsWith("----QCurlBoundary"));
    QVERIFY(form.boundary().length() > 20);

    // 验证初始状态
    QCOMPARE(form.fieldCount(), 0);
}

void TestQCMultipartFormData::testClear()
{
    QCMultipartFormData form;

    // 添加一些字段
    form.addTextField("name", "value");
    form.addTextField("email", "test@example.com");
    QCOMPARE(form.fieldCount(), 2);

    // 清空
    form.clear();
    QCOMPARE(form.fieldCount(), 0);

    // 再次添加应该可以正常工作
    form.addTextField("new", "field");
    QCOMPARE(form.fieldCount(), 1);
}

void TestQCMultipartFormData::testFieldCount()
{
    QCMultipartFormData form;

    QCOMPARE(form.fieldCount(), 0);

    form.addTextField("field1", "value1");
    QCOMPARE(form.fieldCount(), 1);

    form.addTextField("field2", "value2");
    QCOMPARE(form.fieldCount(), 2);

    QByteArray fileData = "test";
    form.addFileField("file", "test.txt", fileData, "text/plain");
    QCOMPARE(form.fieldCount(), 3);
}

// ============================================================================
// 文本字段测试
// ============================================================================

void TestQCMultipartFormData::testAddTextField()
{
    QCMultipartFormData form;
    form.addTextField("username", "alice");

    QCOMPARE(form.fieldCount(), 1);

    QByteArray encoded = form.toByteArray();
    QVERIFY(encoded.contains("Content-Disposition: form-data; name=\"username\""));
    QVERIFY(encoded.contains("alice"));
}

void TestQCMultipartFormData::testAddMultipleTextFields()
{
    QCMultipartFormData form;
    form.addTextField("username", "alice");
    form.addTextField("email", "alice@example.com");
    form.addTextField("age", "25");

    QCOMPARE(form.fieldCount(), 3);

    QByteArray encoded = form.toByteArray();
    QVERIFY(encoded.contains("username"));
    QVERIFY(encoded.contains("alice"));
    QVERIFY(encoded.contains("email"));
    QVERIFY(encoded.contains("alice@example.com"));
    QVERIFY(encoded.contains("age"));
    QVERIFY(encoded.contains("25"));
}

void TestQCMultipartFormData::testTextFieldEncoding()
{
    QCMultipartFormData form;

    // 测试包含换行的文本
    form.addTextField("message", "Hello\nWorld\r\n测试");

    QByteArray encoded = form.toByteArray();
    QVERIFY(encoded.contains("Hello\nWorld\r\n测试"));

    // 测试空值
    form.clear();
    form.addTextField("empty", "");
    encoded = form.toByteArray();
    QVERIFY(encoded.contains("name=\"empty\""));
}

void TestQCMultipartFormData::testHeaderParametersEscapeUnsafeCharacters()
{
    QCMultipartFormData form;
    form.addTextField(QStringLiteral("field\"\r\nX-Bad: yes"), QStringLiteral("text"));
    form.addFileField(QStringLiteral("upload\"\\"),
                      QStringLiteral("evil\"\r\nX-Bad: yes.txt"),
                      QByteArrayLiteral("payload"),
                      QStringLiteral("text/plain\r\nX-Bad: yes"));

    const QByteArray encoded = form.toByteArray();
    QVERIFY(!encoded.contains("\r\nX-Bad:"));
    QVERIFY(encoded.contains("name=\"field\\\"  X-Bad: yes\""));
    QVERIFY(encoded.contains("name=\"upload\\\"\\\\\""));
    QVERIFY(encoded.contains("filename=\"evil\\\"  X-Bad: yes.txt\""));
    QVERIFY(encoded.contains("Content-Type: text/plain\r\n"));
}

// ============================================================================
// 文件字段测试（内存数据）
// ============================================================================

void TestQCMultipartFormData::testAddFileFieldFromByteArray()
{
    QCMultipartFormData form;
    QByteArray fileData = "File content here";
    form.addFileField("file", "test.txt", fileData, "text/plain");

    QCOMPARE(form.fieldCount(), 1);

    QByteArray encoded = form.toByteArray();
    QVERIFY(
        encoded.contains("Content-Disposition: form-data; name=\"file\"; filename=\"test.txt\""));
    QVERIFY(encoded.contains("Content-Type: text/plain"));
    QVERIFY(encoded.contains(fileData));
}

void TestQCMultipartFormData::testFileFieldEncoding()
{
    QCMultipartFormData form;
    const QByteArray fileData = QByteArrayLiteral("Binary\0Data\xFF");
    QCOMPARE(fileData.size(), 12);
    QCOMPARE(fileData.at(6), '\0');
    form.addFileField("binary", "data.bin", fileData, "application/octet-stream");

    QByteArray encoded = form.toByteArray();
    QVERIFY(encoded.contains("filename=\"data.bin\""));
    QVERIFY(encoded.contains("Content-Type: application/octet-stream"));
    const auto headerEnd = encoded.indexOf("\r\n\r\n");
    QVERIFY(headerEnd >= 0);
    QCOMPARE(encoded.mid(headerEnd + 4), fileData + "\r\n--" + form.boundary().toUtf8() + "--\r\n");
}

void TestQCMultipartFormData::testMultipleFileFields()
{
    QCMultipartFormData form;

    form.addFileField("file1", "test1.txt", QByteArray("Content 1"), "text/plain");
    form.addFileField("file2", "test2.txt", QByteArray("Content 2"), "text/plain");
    form.addFileField("file3", "test3.txt", QByteArray("Content 3"), "text/plain");

    QCOMPARE(form.fieldCount(), 3);

    QByteArray encoded = form.toByteArray();
    QVERIFY(encoded.contains("test1.txt"));
    QVERIFY(encoded.contains("Content 1"));
    QVERIFY(encoded.contains("test2.txt"));
    QVERIFY(encoded.contains("Content 2"));
    QVERIFY(encoded.contains("test3.txt"));
    QVERIFY(encoded.contains("Content 3"));
}

// ============================================================================
// 文件字段测试（文件路径）
// ============================================================================

void TestQCMultipartFormData::testAddFileFieldFromPath()
{
    // 创建临时文件
    QString tempPath = m_tempDir + "/test_file.txt";
    QFile tempFile(tempPath);
    QVERIFY(tempFile.open(QIODevice::WriteOnly));
    tempFile.write("Test file content");
    tempFile.close();

    QCMultipartFormData form;
    QVERIFY(form.addFileField("document", tempPath, "text/plain"));

    QCOMPARE(form.fieldCount(), 1);

    QByteArray encoded = form.toByteArray();
    QVERIFY(encoded.contains("Test file content"));
    QVERIFY(encoded.contains("filename=\"test_file.txt\""));

    // 清理
    QFile::remove(tempPath);
}

void TestQCMultipartFormData::testAddFileFieldInvalidPath()
{
    QCMultipartFormData form;

    // 尝试添加不存在的文件
    bool success = form.addFileField("file", "/nonexistent/file.txt");
    QVERIFY(!success);

    // 字段应该没有被添加
    QCOMPARE(form.fieldCount(), 0);
}

void TestQCMultipartFormData::testMimeTypeDetection()
{
    QCMultipartFormData form;

    // 创建不同类型的临时文件
    QString jpgPath = m_tempDir + "/test.jpg";
    QFile jpgFile(jpgPath);
    QVERIFY(jpgFile.open(QIODevice::WriteOnly));
    jpgFile.write("fake jpg");
    jpgFile.close();

    // 不指定 MIME 类型，应该自动推断
    QVERIFY(form.addFileField("image", jpgPath));

    QByteArray encoded = form.toByteArray();
    // QMimeDatabase 应该推断为 image/jpeg
    QVERIFY(encoded.contains("Content-Type: image/jpeg")
            || encoded.contains("Content-Type: image/jpg"));

    // 清理
    QFile::remove(jpgPath);
}

// ============================================================================
// 文件快照语义测试
// ============================================================================

void TestQCMultipartFormData::testPathFieldProducesOwningSnapshot()
{
    const QString tempPath = m_tempDir + "/snapshot.txt";
    QFile tempFile(tempPath);
    QVERIFY(tempFile.open(QIODevice::WriteOnly));
    tempFile.write("Snapshot content");
    tempFile.close();

    QCMultipartFormData form;
    QVERIFY(form.addFileField("snapshot", tempPath, "text/plain"));
    QFile::remove(tempPath);

    const QByteArray encoded = form.toByteArray();
    QVERIFY(encoded.contains("name=\"snapshot\""));
    QVERIFY(encoded.contains("filename=\"snapshot.txt\""));
    QVERIFY(encoded.contains("Snapshot content"));
}

void TestQCMultipartFormData::testSizeMatchesEncodedBodyForFileSnapshotFields()
{
    const QString tempPath = m_tempDir + "/sized.bin";
    QFile tempFile(tempPath);
    QVERIFY(tempFile.open(QIODevice::WriteOnly));
    tempFile.write(QByteArray(4096, 'x'));
    tempFile.close();

    QCMultipartFormData form;
    QVERIFY(form.addFileField("payload", tempPath, "application/octet-stream"));

    const qint64 size        = form.size();
    const QByteArray encoded = form.toByteArray();
    QCOMPARE(size, encoded.size());
    QVERIFY(encoded.contains("filename=\"sized.bin\""));

    QFile::remove(tempPath);
}

// ============================================================================
// 编码输出测试
// ============================================================================

void TestQCMultipartFormData::testToByteArray()
{
    QCMultipartFormData form;
    form.addTextField("name", "alice");
    form.addFileField("file", "test.txt", QByteArray("content"), "text/plain");

    QByteArray encoded = form.toByteArray();

    // 验证结构
    QVERIFY(encoded.contains("----QCurlBoundary"));
    QVERIFY(encoded.contains("Content-Disposition: form-data"));
    QVERIFY(encoded.contains("name=\"name\""));
    QVERIFY(encoded.contains("alice"));
    QVERIFY(encoded.contains("filename=\"test.txt\""));
    QVERIFY(encoded.contains("content"));

    // 验证结束标记
    QString boundary = form.boundary();
    QVERIFY(encoded.endsWith((boundary + "--\r\n").toUtf8()));
}

void TestQCMultipartFormData::testContentType()
{
    QCMultipartFormData form;
    QString contentType = form.contentType();

    QVERIFY(contentType.startsWith("multipart/form-data; boundary="));
    QVERIFY(contentType.contains(form.boundary()));

    // 验证格式
    QVERIFY(contentType.contains("----QCurlBoundary"));
}

void TestQCMultipartFormData::testBoundary()
{
    QCMultipartFormData form;
    QString boundary = form.boundary();

    // 验证格式
    QVERIFY(boundary.startsWith("----QCurlBoundary"));
    QVERIFY(boundary.length() > 20);

    // 验证唯一性（多次创建应该生成不同的 boundary）
    QCMultipartFormData form2;
    QVERIFY(form.boundary() != form2.boundary());
}

void TestQCMultipartFormData::testCustomBoundary()
{
    QCMultipartFormData form;

    const QString fixedBoundary = QStringLiteral("----QCurlBoundaryFixed0123456789");
    QVERIFY(form.setBoundary(fixedBoundary));
    QCOMPARE(form.boundary(), fixedBoundary);

    form.addTextField("name", "alice");
    QByteArray encoded = form.toByteArray();
    QVERIFY(encoded.contains(fixedBoundary.toUtf8()));

    QString contentType = form.contentType();
    QVERIFY(contentType.startsWith("multipart/form-data; boundary="));
    QVERIFY(contentType.contains(fixedBoundary));

    // 非法 boundary：空、包含 CR/LF、包含空白
    QVERIFY(!form.setBoundary(QString()));
    QVERIFY(!form.setBoundary(QStringLiteral("bad\r\nboundary")));
    QVERIFY(!form.setBoundary(QStringLiteral("bad boundary")));
    QCOMPARE(form.boundary(), fixedBoundary);
}

void TestQCMultipartFormData::testSize_data()
{
    QTest::addColumn<QString>("boundary");
    QTest::addColumn<QString>("text");
    QTest::addColumn<QString>("mime");
    QTest::addColumn<bool>("withFields");
    QTest::newRow("empty-form") << QStringLiteral("b") << QString() << QString() << false;
    QTest::newRow("empty-fields") << QStringLiteral("b") << QString() << QString() << true;
    QTest::newRow("escaped-headers") << QStringLiteral("fixed") << QStringLiteral("a\"\\\r\nb")
                                     << QStringLiteral(" \ttext/plain\v\f\r\nInjected: no") << true;
    QTest::newRow("mime-fallback") << QStringLiteral("fixed") << QStringLiteral("value")
                                   << QStringLiteral(" \t\v\f\r\n") << true;
    QTest::newRow("utf8") << QString(70, QLatin1Char('x')) << QStringLiteral("aé中文🎉")
                          << QStringLiteral("application/中文") << true;
    QTest::newRow("unicode-spaces") << QStringLiteral("fixed") << QStringLiteral("name")
                                    << QStringLiteral("\u00a0text/plain\u2003") << true;
    const QString unpaired = QString(QChar(0xd800)) + QLatin1Char('x') + QChar(0xdc00);
    QTest::newRow("unpaired-surrogates") << QStringLiteral("fixed") << unpaired << unpaired << true;
    const QString invalidOnly(QChar(0xd800));
    QTest::newRow("invalid-mime-fallback")
        << QStringLiteral("fixed") << invalidOnly << invalidOnly << true;
    QTest::newRow("invalid-mime-spaces")
        << QStringLiteral("fixed") << invalidOnly
        << invalidOnly + QStringLiteral(" text/plain ") + invalidOnly << true;
    const QString binaryText = QString::fromUtf8("a\0b", 3);
    QTest::newRow("nul") << QStringLiteral("fixed") << binaryText << binaryText << true;
}

void TestQCMultipartFormData::testSize()
{
    QFETCH(QString, boundary);
    QFETCH(QString, text);
    QFETCH(QString, mime);
    QFETCH(bool, withFields);
    QCMultipartFormData form;
    QVERIFY(form.setBoundary(boundary));
    if (withFields) {
        form.addTextField(text, text);
        form.addFileField(text, text, QByteArray("a\0b", 3), mime);
        form.addFileField(QString(), QString(), QByteArray(), QString());
    }
    QCOMPARE(form.size(), qint64(form.toByteArray().size()));
    form.clear();
    QCOMPARE(form.size(), qint64(boundary.size() + 6));
    QCOMPARE(form.toByteArray(), "--" + boundary.toUtf8() + "--\r\n");
}

#ifdef Q_OS_UNIX
void TestQCMultipartFormData::sizeDoesNotReadFilePayload()
{
    constexpr qsizetype kPayloadSize = 1024 * 1024;
    void *mapping
        = mmap(nullptr, kPayloadSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    QVERIFY(mapping != MAP_FAILED);
    const auto releaseMapping = qScopeGuard([mapping] { munmap(mapping, kPayloadSize); });
    const auto payload = QByteArray::fromRawData(static_cast<const char *>(mapping), kPayloadSize);
    QCMultipartFormData form;
    form.addFileField("file", "payload.bin", payload, "application/octet-stream");
    const auto expected = form.toByteArray().size();

    // 子进程只保护借用的 payload；size() 不应读取或复制它，父进程保留正常测试生命周期。
    const auto child = fork();
    QVERIFY(child >= 0);
    if (child == 0) {
        std::signal(SIGSEGV, SIG_DFL);
        std::signal(SIGBUS, SIG_DFL);
        const rlimit noCore{0, 0};
        if (setrlimit(RLIMIT_CORE, &noCore) != 0
            || mprotect(mapping, kPayloadSize, PROT_NONE) != 0) {
            _exit(2);
        }
        _exit(form.size() == expected ? 0 : 3);
    }
    int status = 0;
    QCOMPARE(waitpid(child, &status, 0), child);
    QVERIFY2(WIFEXITED(status), "size() 读取了无需访问的文件 payload");
    QCOMPARE(WEXITSTATUS(status), 0);
}
#endif

// ============================================================================
// 边界情况测试
// ============================================================================

void TestQCMultipartFormData::testEmptyFormData()
{
    QCMultipartFormData form;

    QCOMPARE(form.fieldCount(), 0);

    QByteArray encoded = form.toByteArray();
    QString boundary   = form.boundary();

    // 空表单应该只有结束标记或为空
    // 不同实现可能有不同的处理方式
    QVERIFY(encoded.isEmpty() || encoded == (boundary + "--\r\n").toUtf8()
            || encoded == ("--" + boundary + "--\r\n").toUtf8());
}

void TestQCMultipartFormData::testSpecialCharactersInFields()
{
    QCMultipartFormData form;

    // 测试特殊字符
    form.addTextField("special", "Value with \"quotes\" and \r\n newlines");
    form.addTextField("unicode", "中文字符 🎉 emoji");

    QByteArray encoded = form.toByteArray();
    QVERIFY(!encoded.isEmpty());
    QVERIFY(encoded.contains("quotes"));
    QVERIFY(encoded.contains("中文字符"));
}

void TestQCMultipartFormData::testLargeFileField()
{
    QCMultipartFormData form;

    // 创建一个较大的文件（1MB）
    QByteArray largeData(1024 * 1024, 'X');
    form.addFileField("large", "large.bin", largeData, "application/octet-stream");

    QCOMPARE(form.fieldCount(), 1);

    qint64 size = form.size();
    QVERIFY(size > 1024 * 1024);

    QByteArray encoded = form.toByteArray();
    QVERIFY(encoded.size() > 1024 * 1024);
    QVERIFY(encoded.contains("large.bin"));
}

// ============================================================================
// Qt Test 主函数
// ============================================================================

QTEST_MAIN(TestQCMultipartFormData)
#include "tst_QCMultipartFormData.moc"
