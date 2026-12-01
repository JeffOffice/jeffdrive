#pragma once
// A box for a secret (a key, a passphrase): the characters are hidden as they are typed, a Show/Hide button lets the person look,
// and the text is never copied anywhere but where the person puts it. Nothing here logs it, and clear() empties it.

#include <QWidget>

class QLineEdit;
class QToolButton;

namespace jd {

class SecretEdit : public QWidget {
    Q_OBJECT
public:
    explicit SecretEdit(QWidget *parent = nullptr);
    QLineEdit *lineEdit() const { return m_line; }
    QString text() const;
    void setText(const QString &text);        // (no textEdited)
    void clear();                              // empties it and hides the characters again
    void setPlaceholderText(const QString &text);
    void setAccessibleName(const QString &name);   // for the box and for its Show/Hide button

Q_SIGNALS:
    void textEdited(const QString &text);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void showChars(bool on);
    QLineEdit *m_line;
    QToolButton *m_show;
};

} // namespace jd
