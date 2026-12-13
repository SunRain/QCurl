/**
 * @file QCMultipartFormData.cpp
 * @brief Multipart/form-data 编码器实现
 */

#include "QCMultipartFormData.h"

#include "private/QCMultipartHeaderEncoding_p.h"

#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QMimeDatabase>
#include <QMimeType>
#include <QRandomGenerator>
#include <QSharedData>
#include <QStringView>

#include <utility>

namespace QCurl {

namespace {

constexpr char kDisposition[]     = "Content-Disposition: form-data; name=\"";
constexpr char kFileName[]        = "; filename=\"";
constexpr char kContentType[]     = "Content-Type: ";
constexpr char kDefaultMimeType[] = "application/octet-stream";

/// 表示一个 multipart part，文本字段和内存文件字段共用同一结构。
struct QCMultipartField
{
    QString name;
    // 文本字段使用 value；文件字段使用 fileName/mimeType/fileData。
    QString value;
    QString fileName;
    QString mimeType;
    QByteArray fileData;
    bool isFile = false;
};

QString generateBoundary()
{
    // 固定前缀便于调试，随机尾部降低与 payload 内容冲突的概率。
    QString randomPart;
    for (int i = 0; i < 16; ++i) {
        randomPart.append(QString::number(QRandomGenerator::global()->bounded(16), 16));
    }

    return QStringLiteral("----QCurlBoundary%1").arg(randomPart);
}

QString guessMimeType(const QString &fileName)
{
    QMimeDatabase mimeDb;
    QMimeType mimeType = mimeDb.mimeTypeForFile(fileName, QMimeDatabase::MatchExtension);

    if (mimeType.isValid()) {
        return mimeType.name();
    }

    return QStringLiteral("application/octet-stream");
}

qint64 utf8CharacterSize(QStringView value, qsizetype &index)
{
    const auto character = value[index];
    const auto code      = character.unicode();
    if (code < 0x80) {
        return 1;
    }
    if (code < 0x800) {
        return 2;
    }
    if (character.isHighSurrogate() && index + 1 < value.size()
        && value[index + 1].isLowSurrogate()) {
        ++index;
        return 4;
    }
    // QString::toUtf8() 不保留未配对的代理项。
    return character.isSurrogate() ? 0 : 3;
}

qint64 utf8Size(QStringView value, bool quoted = false)
{
    qint64 size = 0;
    for (qsizetype index = 0; index < value.size(); ++index) {
        if (quoted && (value[index] == QLatin1Char('"') || value[index] == QLatin1Char('\\'))) {
            ++size;
        }
        size += utf8CharacterSize(value, index);
    }
    return size;
}

bool isHeaderWhitespace(QChar character)
{
    const auto code = character.unicode();
    return code == ' ' || (code >= '\t' && code <= '\r');
}

qint64 mimeTypeSize(QStringView value)
{
    qint64 size              = 0;
    qint64 pendingWhitespace = 0;
    for (qsizetype index = 0; index < value.size(); ++index) {
        const auto character = value[index];
        if (character == QLatin1Char('\r') || character == QLatin1Char('\n')) {
            break;
        }
        if (isHeaderWhitespace(character)) {
            pendingWhitespace += size > 0 ? 1 : 0;
            continue;
        }
        const auto bytes = utf8CharacterSize(value, index);
        if (bytes > 0) {
            size += pendingWhitespace + bytes;
            pendingWhitespace = 0;
        }
    }
    // 字节串 trimmed() 只裁剪 ASCII 空白，不能用 QString 的 Unicode 空白规则替代。
    return size == 0 ? sizeof(kDefaultMimeType) - 1 : size;
}

qint64 fieldSize(qint64 boundarySize, const QCMultipartField &field)
{
    qint64 size = 2 + boundarySize + 2 + sizeof(kDisposition) - 1 + utf8Size(field.name, true) + 1;
    if (field.isFile) {
        size += sizeof(kFileName) - 1 + utf8Size(field.fileName, true) + 3;
        size += sizeof(kContentType) - 1 + mimeTypeSize(field.mimeType) + 2;
        size += field.fileData.size();
    } else {
        size += 2 + utf8Size(field.value);
    }
    return size + 4; // 头部终止空行和 payload 后的 CRLF。
}

void appendField(QByteArray &result, const QByteArray &boundary, const QCMultipartField &field)
{
    result.append("--").append(boundary).append("\r\n");
    result.append(kDisposition).append(Internal::encodeMultipartHeaderQuotedString(field.name));
    result.append('"');
    if (field.isFile) {
        result.append(kFileName).append(Internal::encodeMultipartHeaderQuotedString(field.fileName));
        result.append("\"\r\n").append(kContentType);
        result.append(Internal::sanitizeMultipartHeaderValue(field.mimeType, kDefaultMimeType));
        result.append("\r\n\r\n").append(field.fileData);
    } else {
        result.append("\r\n\r\n").append(field.value.toUtf8());
    }
    result.append("\r\n");
}

} // namespace

/// Multipart 表单的共享字段存储，序列化只读取当前值快照。
class QCMultipartFormDataData : public QSharedData
{
public:
    QString boundary = generateBoundary();
    QList<QCMultipartField> fields;
};

QCMultipartFormData::QCMultipartFormData()
    : d(new QCMultipartFormDataData)
{}

QCMultipartFormData::QCMultipartFormData(const QCMultipartFormData &other) = default;

QCMultipartFormData::QCMultipartFormData(QCMultipartFormData &&other) noexcept
{
    d.swap(other.d);
}

QCMultipartFormData::~QCMultipartFormData() = default;

QCMultipartFormData &QCMultipartFormData::operator=(const QCMultipartFormData &other) = default;

QCMultipartFormData &QCMultipartFormData::operator=(QCMultipartFormData &&other) noexcept
{
    QCMultipartFormData moved(std::move(other));
    swap(moved);
    return *this;
}

void QCMultipartFormData::swap(QCMultipartFormData &other) noexcept
{
    d.swap(other.d);
}

void QCMultipartFormData::addTextField(const QString &name, const QString &value)
{
    QCMultipartField field;
    field.name   = name;
    field.value  = value;
    field.isFile = false;

    d->fields.append(field);
}

bool QCMultipartFormData::addFileField(const QString &fieldName, const QString &filePath)
{
    return addFileField(fieldName, filePath, QString());
}

bool QCMultipartFormData::addFileField(const QString &fieldName,
                                       const QString &filePath,
                                       const QString &mimeType)
{
    QFileInfo fileInfo(filePath);
    if (!fileInfo.exists() || !fileInfo.isReadable()) {
        qWarning() << "QCMultipartFormData: File not found or not readable:" << filePath;
        return false;
    }

    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "QCMultipartFormData: Cannot open file:" << filePath;
        return false;
    }

#ifdef QCURL_ENABLE_TEST_HOOKS
    if (qEnvironmentVariableIsSet("QCURL_TEST_MULTIPART_READ_FAILURE")) {
        static_cast<void>(file.read(1));
        qWarning("QCMultipartFormData: injected partial file read failure");
        return false;
    }
#endif
    QByteArray fileData = file.readAll();
    if (file.error() != QFileDevice::NoError) {
        qWarning() << "QCMultipartFormData: Cannot read file:" << file.errorString();
        return false;
    }
    file.close();

    QString actualMimeType = mimeType;
    if (actualMimeType.isEmpty()) {
        actualMimeType = guessMimeType(fileInfo.fileName());
    }

    addFileField(fieldName, fileInfo.fileName(), fileData, actualMimeType);
    return true;
}

void QCMultipartFormData::addFileField(const QString &fieldName,
                                       const QString &fileName,
                                       const QByteArray &fileData,
                                       const QString &mimeType)
{
    QCMultipartField field;
    field.name     = fieldName;
    field.fileName = fileName;
    field.fileData = fileData;
    field.mimeType = mimeType.isEmpty() ? QStringLiteral("application/octet-stream") : mimeType;
    field.isFile   = true;

    d->fields.append(field);
}

QByteArray QCMultipartFormData::toByteArray() const
{
    QByteArray result;
    result.reserve(size());
    const QByteArray boundary = d->boundary.toUtf8();
    for (const QCMultipartField &field : d->fields) {
        appendField(result, boundary, field);
    }
    result.append("--").append(boundary).append("--\r\n");

    return result;
}

QString QCMultipartFormData::contentType() const
{
    QString parameter = d->boundary;
    if (parameter.contains(QLatin1Char('(')) || parameter.contains(QLatin1Char(')'))
        || parameter.contains(QLatin1Char(',')) || parameter.contains(QLatin1Char('/'))
        || parameter.contains(QLatin1Char(':')) || parameter.contains(QLatin1Char('='))
        || parameter.contains(QLatin1Char('?'))) {
        parameter = QLatin1Char('"') + parameter + QLatin1Char('"');
    }
    return QStringLiteral("multipart/form-data; boundary=%1").arg(parameter);
}

QString QCMultipartFormData::boundary() const
{
    return d->boundary;
}

bool QCMultipartFormData::setBoundary(const QString &boundary)
{
    if (boundary.isEmpty()) {
        qWarning() << "QCMultipartFormData: boundary cannot be empty";
        return false;
    }
    if (boundary.size() > 70) {
        qWarning() << "QCMultipartFormData: boundary too long:" << boundary.size();
        return false;
    }
    if (boundary.contains(QLatin1Char('\r')) || boundary.contains(QLatin1Char('\n'))) {
        qWarning() << "QCMultipartFormData: boundary contains CR/LF";
        return false;
    }
    if (boundary.contains(QLatin1Char(' ')) || boundary.contains(QLatin1Char('\t'))) {
        qWarning() << "QCMultipartFormData: boundary contains whitespace";
        return false;
    }

    const QString punctuation = QStringLiteral("'()+_,-./:=?");
    for (const auto character : boundary) {
        const auto code         = character.unicode();
        const bool alphanumeric = (code >= 'a' && code <= 'z') || (code >= 'A' && code <= 'Z')
                                  || (code >= '0' && code <= '9');
        if (!alphanumeric && !punctuation.contains(character)) {
            qWarning("QCMultipartFormData: invalid boundary character");
            return false;
        }
    }
    d->boundary = boundary;
    return true;
}

qint64 QCMultipartFormData::size() const
{
    const qint64 boundarySize = d->boundary.size();
    qint64 size               = boundarySize + 6;
    for (const auto &field : d->fields) {
        size += fieldSize(boundarySize, field);
    }
    return size;
}

int QCMultipartFormData::fieldCount() const
{
    return d->fields.size();
}

void QCMultipartFormData::clear()
{
    d->fields.clear();
}

} // namespace QCurl
