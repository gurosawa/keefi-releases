#pragma once
#include <QByteArray>
#include <QDataStream>
#include <QIODevice>
#include <QMap>
#include <QStringList>

#include <utility>
#include <zlib.h>

namespace keefi::test {
using Parts = QMap<QByteArray, QByteArray>;
inline QByteArray packed(const Parts& parts) {
    QByteArray zip, central;
    QDataStream out(&zip, QIODevice::WriteOnly), index(&central, QIODevice::WriteOnly);
    for (auto* stream : {&out, &index})
        stream->setByteOrder(QDataStream::LittleEndian);
    for (auto part = parts.cbegin(); part != parts.cend(); ++part) {
        const auto& data = part.value();
        const auto& name = part.key();
        const quint32 offset = quint32(zip.size());
        const auto wrapped = qCompress(data, 6);
        if (wrapped.size() <= 10)
            return {};
        // qCompress prefixes the original size and zlib wraps the DEFLATE
        // stream with a two-byte header and a four-byte Adler checksum.
        const auto packed = wrapped.mid(6, wrapped.size() - 10);
        const auto checksum = quint32(crc32(0, reinterpret_cast<const Bytef*>(data.constData()), uInt(data.size())));
        out << quint32(0x04034b50);
        index << quint32(0x02014b50) << quint16(20);
        for (auto* stream : {&out, &index})
            *stream << quint16(20) << quint16(0) << quint16(8) << quint32(0) << checksum << quint32(packed.size())
                    << quint32(data.size()) << quint16(name.size()) << quint16(0);
        index << quint16(0) << quint16(0) << quint16(0) << quint32(0) << offset;
        index.writeRawData(name.data(), name.size());
        out.writeRawData(name.data(), name.size());
        out.writeRawData(packed.data(), packed.size());
    }
    const quint32 centralOffset = quint32(zip.size());
    out.writeRawData(central.data(), central.size());
    out << quint32(0x06054b50) << quint32(0) << quint16(parts.size()) << quint16(parts.size())
        << quint32(central.size()) << centralOffset << quint16(0);
    return zip;
}
// A DEFLATE workbook made independently of the application's uncompressed
// inline-string exporter. No Excel installation or user file is needed.
inline QByteArray sampleWorkbook(bool macro = false, bool external = false) {
    Parts parts;
    parts["[Content_Types].xml"] =
        R"(<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/></Types>)";
    if (macro)
        parts["[Content_Types].xml"].replace("openxmlformats-officedocument.spreadsheetml.sheet.main+xml",
                                             "ms-excel.sheet.macroEnabled.main+xml");
    parts["_rels/.rels"] =
        R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="root" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/></Relationships>)";
    parts["xl/workbook.xml"] =
        R"(<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><workbookPr date1904="1"/><sheets><sheet name="12월" sheetId="1" r:id="days"/><sheet name="1월" sheetId="2" r:id="next"/></sheets></workbook>)";
    parts["xl/_rels/workbook.xml.rels"] =
        R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="days" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/one.xml"/><Relationship Id="next" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="/xl/worksheets/two.xml"/><Relationship Id="shared" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/sharedStrings" Target="sharedStrings.xml"/></Relationships>)";
    parts["xl/sharedStrings.xml"] =
        R"(<sst xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><si><t>날짜</t></si><si><t>손익</t></si><si><t>메모</t></si><si><r><t>합성 </t></r><r><t>복기</t></r><rPh sb="0" eb="2"><t>읽는 법</t></rPh></si></sst>)";
    const QByteArray header =
        R"(<worksheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><sheetData><row r="1"><c r="A1" t="s"><v>0</v></c><c r="B1" t="s"><v>1</v></c><c r="C1" t="s"><v>2</v></c></row>)";
    const QByteArray footer = "</sheetData></worksheet>";
    parts["xl/worksheets/one.xml"] =
        header +
        R"(<row r="2"><c r="A2"><v>44919</v></c><c r="B2"><v>42000</v></c><c r="C2" t="s"><v>3</v></c></row><row r="3"><c r="A3"><v>44920</v></c><c r="B3"><f>1+1</f><v>999999</v></c></row><row r="4"><c r="A4"><v>44921</v></c><c r="B4" t="e"><v>#VALUE!</v></c></row>)" +
        footer;
    parts["xl/worksheets/two.xml"] =
        header +
        R"(<row r="2"><c r="A2" t="inlineStr"><is><t>2027-01-02</t><rPh sb="0" eb="1"><t>읽는 법</t></rPh></is></c><c r="B2"><v>-0.003</v></c></row>)" +
        footer;
    if (external)
        parts["xl/worksheets/_rels/one.xml.rels"] =
            R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="external" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/hyperlink" TargetMode="External" Target="https://example.invalid/blocked"/></Relationships>)";

    return packed(parts);
}

// Inline-string sheets as spreadsheet programs save them. An empty text is an
// absent cell and a leading "=" makes a formula with a cached value. "<" starts
// the attributes and content of a cell as they are, and a row that starts with
// "<mergeCells" follows the cells. `settings` go behind the list of sheets.
inline QByteArray workbookWith(const QList<std::pair<QByteArray, QList<QStringList>>>& sheets, Parts parts = {},
                               const QByteArray& settings = {}) {
    const QByteArray office = "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
    const QByteArray rels = R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">)";
    const QByteArray main = "http://schemas.openxmlformats.org/spreadsheetml/2006/main";
    QByteArray names, targets;
    for (int i = 0; i < sheets.size(); ++i) {
        const auto& [name, rows] = sheets.at(i);
        const auto id = "s" + QByteArray::number(i + 1);
        // A sheet without rows stands for a chart that fills a whole tab.
        const bool chart = rows.isEmpty();
        const auto path = (chart ? "chartsheets/" : "worksheets/") + id + ".xml";
        names += "<sheet name=\"" + name + "\" sheetId=\"" + QByteArray::number(i + 1) + "\" r:id=\"" + id + "\"/>";
        targets += "<Relationship Id=\"" + id + "\" Type=\"" + office + (chart ? "/chartsheet" : "/worksheet") +
                   "\" Target=\"" + path + "\"/>";
        QByteArray body =
            chart ? "<chartsheet xmlns=\"" + main + "\">" : "<worksheet xmlns=\"" + main + "\"><sheetData>";
        QByteArray merged;
        for (int r = 0; r < rows.size(); ++r) {
            if (rows.at(r).value(0).startsWith("<mergeCells")) {
                merged = rows.at(r).first().toUtf8();
                continue;
            }
            body += "<row r=\"" + QByteArray::number(r + 1) + "\">";
            for (int c = 0; c < rows.at(r).size(); ++c) {
                const auto& text = rows.at(r).at(c);
                if (text.isEmpty())
                    continue;
                QByteArray letters;
                for (int n = c + 1; n > 0; n = (n - 1) / 26)
                    letters.prepend(char('A' + (n - 1) % 26));
                body += "<c r=\"" + letters + QByteArray::number(r + 1) + "\"";
                body += text.startsWith('<') ? text.mid(1).toUtf8() + "</c>"
                        : text.startsWith('=')
                            ? "><f>" + text.mid(1).toUtf8() + "</f><v>7</v></c>"
                            : " t=\"inlineStr\"><is><t>" + text.toHtmlEscaped().toUtf8() + "</t></is></c>";
            }
            body += "</row>";
        }
        parts["xl/" + path] = body + (chart ? "</chartsheet>" : "</sheetData>" + merged + "</worksheet>");
    }
    parts["[Content_Types].xml"] =
        R"(<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="xml" ContentType="application/xml"/></Types>)";
    parts["xl/workbook.xml"] = "<workbook xmlns=\"" + main + "\" xmlns:r=\"" + office + "\"><sheets>" + names +
                               "</sheets>" + settings + "</workbook>";
    parts["xl/_rels/workbook.xml.rels"] = rels + targets + "</Relationships>";
    return packed(parts);
}
} // namespace keefi::test
