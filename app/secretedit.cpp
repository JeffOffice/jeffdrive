#include "secretedit.h"

#include <QHBoxLayout>
#include <QLineEdit>
#include <QToolButton>

namespace jd {

SecretEdit::SecretEdit(QWidget *parent) : QWidget(parent)
{
    auto *h = new QHBoxLayout(this);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(6);
    m_line = new QLineEdit(this);
    m_line->setObjectName(QStringLiteral("line"));
    m_line->setEchoMode(QLineEdit::Password);
    // no suggestions, no remembered words, no capital at the start: it is a secret
    m_line->setInputMethodHints(Qt::ImhHiddenText | Qt::ImhNoPredictiveText | Qt::ImhNoAutoUppercase | Qt::ImhSensitiveData);
    m_show = new QToolButton(this);
    m_show->setObjectName(QStringLiteral("show"));
    m_show->setCheckable(true);
    m_show->setText(tr("Show"));
    m_show->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_show->setAutoRaise(false);
    h->addWidget(m_line, 1);
    h->addWidget(m_show);
    setFocusProxy(m_line);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    connect(m_line, &QLineEdit::textEdited, this, &SecretEdit::textEdited);
    connect(m_show, &QToolButton::toggled, this, &SecretEdit::showChars);
}

QString SecretEdit::text() const { return m_line->text(); }

void SecretEdit::setText(const QString &text)
{
    if (m_line->text() != text) m_line->setText(text);
}

void SecretEdit::clear()
{
    m_line->clear();
    m_show->setChecked(false);
    m_line->setEchoMode(QLineEdit::Password);
}

void SecretEdit::setPlaceholderText(const QString &text) { m_line->setPlaceholderText(text); }

void SecretEdit::setAccessibleName(const QString &name)
{
    QWidget::setAccessibleName(name);
    m_line->setAccessibleName(name);
    m_show->setAccessibleName(tr("Show or hide %1").arg(name));
}

void SecretEdit::showChars(bool on)
{
    m_line->setEchoMode(on ? QLineEdit::Normal : QLineEdit::Password);
    m_show->setText(on ? tr("Hide") : tr("Show"));
}

} // namespace jd
