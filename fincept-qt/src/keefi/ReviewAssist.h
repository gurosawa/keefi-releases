#pragma once
#include "keefi/JournalFile.h"
#include "keefi/ReportAnalytics.h"

namespace keefi::report {
struct PromptTemplate {
    QString key, title, text;
    bool weekly = false;
};
QList<PromptTemplate> promptTemplates();
QString reviewRules();
bool safeTemplate(const QString& text);
QString composePrompt(const QString& text, QString* error = nullptr);
// Only typed aggregates can reach the clipboard/file projection. It cannot
// read the vault, an event, an account, a journal entry or an attachment.
Sheet analysisSheet(const Statistics&);
QString previewTable(const Sheet&);
} // namespace keefi::report
