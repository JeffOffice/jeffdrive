#include "setupscreens.h"

#include "secretedit.h"
#include "storagepresets.h"

#include "app/icons.h"

#include <QButtonGroup>
#include <QCheckBox>
#include <QCoreApplication>
#include <QEvent>
#include <QFontDatabase>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPainterPath>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalBlocker>
#include <QVBoxLayout>

namespace jd {

namespace {

enum class Tone { Normal, Muted, Danger };

// A label whose text is plain, wraps, and takes its color from the theme as the theme changes.
class ToneLabel : public QLabel {
public:
    ToneLabel(const QString &text, Tone tone, QWidget *parent) : QLabel(text, parent), m_tone(tone)
    {
        setTextFormat(Qt::PlainText);
        setWordWrap(true);
        apply();
    }

protected:
    void changeEvent(QEvent *e) override
    {
        QLabel::changeEvent(e);
        if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange || e->type() == QEvent::StyleChange) apply();
    }

private:
    void apply()
    {
        if (m_tone == Tone::Normal) return;
        const QColor c = m_tone == Tone::Muted ? jp::uiMuted() : jp::uiDanger();
        QPalette p = palette();
        if (p.color(QPalette::WindowText) == c) return;
        p.setColor(QPalette::WindowText, c);
        setPalette(p);
    }
    Tone m_tone;
};

// A button that looks like an underlined link (the small ones beside Back, Cancel, and Continue).
class LinkButton : public QPushButton {
public:
    LinkButton(const QString &text, QWidget *parent) : QPushButton(text, parent)
    {
        setFlat(true);
        setAutoDefault(false);
        setCursor(Qt::PointingHandCursor);
        QFont f = font();
        f.setUnderline(true);
        f.setPixelSize(12);
        setFont(f);
        apply();
    }

protected:
    void changeEvent(QEvent *e) override
    {
        QPushButton::changeEvent(e);
        if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange) apply();
    }

private:
    void apply()
    {
        const QString sheet = QStringLiteral("QPushButton { border: none; background: transparent; padding: 2px 0; color: %1; }").arg(jp::uiMuted().name());
        if (styleSheet() != sheet) setStyleSheet(sheet);
    }
};

// One of the six services in the list: a card that gets a heavier border when it is the one chosen.
class ServiceButton : public QPushButton {
public:
    explicit ServiceButton(const QString &text, QWidget *parent) : QPushButton(text, parent)
    {
        setCheckable(true);
        setAutoDefault(false);
        setFocusPolicy(Qt::StrongFocus);
        apply();
    }

protected:
    void changeEvent(QEvent *e) override
    {
        QPushButton::changeEvent(e);
        if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange) apply();
    }

private:
    void apply()
    {
        const QColor edge = jp::uiDark() ? jp::uiLine().lighter(140) : jp::uiLine().darker(112);
        const QString sheet = QStringLiteral(
                                  "QPushButton { text-align: left; border: 1px solid %1; border-radius: 6px; background: %2; padding: 8px 10px; }"
                                  "QPushButton:checked { border: 2px solid %3; padding: 7px 9px; font-weight: 600; }"
                                  "QPushButton:focus { border: 2px solid %4; padding: 7px 9px; }")
                                  .arg(edge.name(), jp::uiCard().name(), jp::uiAccent().name(), jp::focusRingColor().name());
        if (styleSheet() != sheet) setStyleSheet(sheet);
    }
};

QColor okColor() { return jp::uiDark() ? QColor(0x4C, 0xB8, 0x78) : QColor(0x13, 0x77, 0x3A); }

QLabel *makeLabel(QWidget *parent, const char *name, Tone tone = Tone::Normal, const QString &text = QString())
{
    auto *l = new ToneLabel(text, tone, parent);
    l->setObjectName(QString::fromLatin1(name));
    return l;
}

QPushButton *makeButton(QWidget *parent, const char *name, const QString &text)
{
    auto *b = new QPushButton(text, parent);
    b->setObjectName(QString::fromLatin1(name));
    b->setAutoDefault(false);
    return b;
}

QPushButton *makeLink(QWidget *parent, const char *name, const QString &text)
{
    auto *b = new LinkButton(text, parent);
    b->setObjectName(QString::fromLatin1(name));
    return b;
}

QLineEdit *makeEdit(QWidget *parent, const char *name)
{
    auto *e = new QLineEdit(parent);
    e->setObjectName(QString::fromLatin1(name));
    return e;
}

SecretEdit *makeSecret(QWidget *parent, const char *name)
{
    auto *s = new SecretEdit(parent);
    s->setObjectName(QString::fromLatin1(name));
    return s;
}

// A label and the box it names, in one row of a form: the label is the box's buddy and its accessible name.
struct FormRow {
    QLabel *label = nullptr;
    QWidget *field = nullptr;
    void setVisible(bool on) const
    {
        label->setVisible(on);
        field->setVisible(on);
    }
};

FormRow addRow(QGridLayout *grid, QWidget *parent, const QString &text, QWidget *field, QWidget *accessible = nullptr)
{
    auto *l = new QLabel(text, parent);
    l->setTextFormat(Qt::PlainText);
    l->setBuddy(field);
    const int row = grid->count() / 2;   // (two items to a row)
    grid->addWidget(l, row, 0, Qt::AlignTop);
    grid->addWidget(field, row, 1);
    if (auto *s = qobject_cast<SecretEdit *>(field)) s->setAccessibleName(text);
    else (accessible ? accessible : field)->setAccessibleName(text);
    return {l, field};
}

QGridLayout *makeForm(QWidget *parent)
{
    auto *g = new QGridLayout;
    g->setHorizontalSpacing(12);
    g->setVerticalSpacing(8);
    g->setColumnMinimumWidth(0, 110);
    g->setColumnStretch(1, 1);
    Q_UNUSED(parent);
    return g;
}

// A frame with the card's color and line (the lists and the key's box).
class Card : public QFrame {
public:
    explicit Card(QWidget *parent) : QFrame(parent) { setFrameShape(QFrame::NoFrame); }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setBrush(jp::uiCard());
        p.setPen(m_danger ? jp::uiDanger() : jp::uiLine());
        p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), 8, 8);
    }
    void changeEvent(QEvent *e) override
    {
        QFrame::changeEvent(e);
        if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::StyleChange) update();
    }

public:
    void setDanger(bool on)
    {
        m_danger = on;
        update();
    }

private:
    bool m_danger = false;
};

// The round mark at the head of a row of the test's list.
class Dot : public QWidget {
public:
    Dot(BucketRow::Kind kind, QWidget *parent) : QWidget(parent), m_kind(kind)
    {
        setFixedSize(18, 18);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF r = QRectF(rect()).adjusted(0.75, 0.75, -0.75, -0.75);
        QColor fill;
        QString glyph;
        switch (m_kind) {
        case BucketRow::Kind::Ok: fill = okColor(); glyph = QStringLiteral("✓"); break;
        case BucketRow::Kind::Problem: fill = jp::uiDanger(); glyph = QStringLiteral("!"); break;
        case BucketRow::Kind::Note: glyph = QStringLiteral("i"); break;
        case BucketRow::Kind::NotRun: break;
        }
        if (fill.isValid()) {
            p.setPen(Qt::NoPen);
            p.setBrush(fill);
            p.drawEllipse(r);
            p.setPen(jp::uiWindow());
        } else {
            p.setPen(QPen(jp::uiMuted(), 1.5));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(r);
            p.setPen(jp::uiMuted());
        }
        QFont f = font();
        f.setPixelSize(11);
        f.setBold(true);
        p.setFont(f);
        p.drawText(rect(), Qt::AlignCenter, glyph);
    }
    void changeEvent(QEvent *e) override
    {
        QWidget::changeEvent(e);
        if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::StyleChange) update();
    }

private:
    BucketRow::Kind m_kind;
};

void clearLayout(QLayout *l)
{
    while (QLayoutItem *item = l->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        if (QLayout *sub = item->layout()) clearLayout(sub);
        delete item;
    }
}

void setTextIfChanged(QLineEdit *e, const QString &text)
{
    if (e->text() != text) e->setText(text);
}

void setChecked(QAbstractButton *b, bool on)
{
    if (b->isChecked() == on) return;
    const QSignalBlocker block(b);
    b->setChecked(on);
}

QString tr1(const char *text) { return QCoreApplication::translate("jd::SetupScreens", text); }

// ------------------------------------------------------------------------------------------------ Start

class StartPage : public SetupPage {
public:
    StartPage(SetupModel *model, SetupWindow::Hooks *h, QWidget *parent) : SetupPage(model, h, parent)
    {
        m_title = makeTitle();
        m_title->setText(tr1("What would you like to do?"));
        m_new = new QRadioButton(tr1("Set up a new drive"), this);
        m_new->setObjectName(QStringLiteral("intentNew"));
        m_existing = new QRadioButton(tr1("Add this computer to a drive I already have"), this);
        m_existing->setObjectName(QStringLiteral("intentExisting"));
        body()->addWidget(m_title);
        body()->addWidget(m_new);
        body()->addWidget(m_existing);
        m_status = makeLabel(this, "storeStatus", Tone::Muted);
        m_retry = makeButton(this, "storeRetry", tr1("Try Again"));
        body()->addWidget(m_status);
        auto *row = new QHBoxLayout;
        row->addWidget(m_retry);
        row->addStretch(1);
        body()->addLayout(row);
        body()->addStretch(1);
        connect(m_new, &QRadioButton::clicked, this, [this] { m->setIntent(SetupIntent::NewDrive); });
        connect(m_existing, &QRadioButton::clicked, this, [this] { m->setIntent(SetupIntent::ExistingDrive); });
        connect(m_retry, &QPushButton::clicked, this, [this] { m->recheckPasswordStore(); });
    }
    void refresh() override
    {
        setChecked(m_new, m->intent() == SetupIntent::NewDrive);
        setChecked(m_existing, m->intent() == SetupIntent::ExistingDrive);
        const PasswordStore s = m->passwordStore();
        m_status->setText(s == PasswordStore::Checking ? tr1("Checking this computer's password store...") : QString());
        m_status->setVisible(s == PasswordStore::Checking);
        m_retry->setVisible(s == PasswordStore::NoStore || s == PasswordStore::Denied || s == PasswordStore::Other);
    }
    void focusFirst() override { m_new->setFocus(); }

private:
    QLabel *m_title, *m_status;
    QRadioButton *m_new, *m_existing;
    QPushButton *m_retry;
};

// ------------------------------------------------------------------------------------------------ Storage

class StoragePage : public SetupPage {
public:
    StoragePage(SetupModel *model, SetupWindow::Hooks *h, QWidget *parent) : SetupPage(model, h, parent)
    {
        m_title = makeTitle();
        m_title->setText(tr1("Where will your files be stored?"));
        body()->addWidget(m_title);
        body()->setSpacing(12);
        auto *grid = new QGridLayout;
        grid->setSpacing(8);
        auto *group = new QButtonGroup(this);
        const QList<Preset> all = presets();
        for (const Preset &p : all) {
            const bool other = p.service == Service::Other;
            QPushButton *b = other ? static_cast<QPushButton *>(new LinkButton(p.name, this)) : new ServiceButton(p.name, this);
            if (!other) group->addButton(b);
            const int i = int(p.service);
            const Service service = p.service;
            connect(b, &QPushButton::clicked, this, [this, service] { m->setService(service); });
            if (service == Service::Other) {
                b->setObjectName(QStringLiteral("serviceOther"));
                m_other = b;
            } else {
                b->setObjectName(QStringLiteral("service%1").arg(i));
                grid->addWidget(b, i / 2, i % 2);
            }
            m_services << b;
        }
        body()->addLayout(grid);
        // "Another S3 service" is a small link under the six
        auto *otherRow = new QHBoxLayout;
        otherRow->addWidget(m_other);
        otherRow->addStretch(1);
        body()->addLayout(otherRow);

        auto *form = makeForm(this);
        m_accountId = makeEdit(this, "field_AccountId");
        m_address = makeEdit(this, "field_Address");
        m_region = makeEdit(this, "field_Region");
        m_bucket = makeEdit(this, "field_Bucket");
        m_accessKey = makeSecret(this, "field_AccessKey");
        m_secretKey = makeSecret(this, "field_SecretKey");
        m_rows[FieldId::AccountId] = addRow(form, this, QString(), m_accountId);
        m_rows[FieldId::Address] = addRow(form, this, QString(), m_address);
        m_rows[FieldId::Region] = addRow(form, this, QString(), m_region);
        m_rows[FieldId::Bucket] = addRow(form, this, QString(), m_bucket);
        m_rows[FieldId::AccessKey] = addRow(form, this, QString(), m_accessKey);
        m_rows[FieldId::SecretKey] = addRow(form, this, QString(), m_secretKey);
        body()->addLayout(form);
        // every box has its name from the start (refresh() gives a service's own words to the boxes it uses)
        for (const Preset &p : presets())
            for (const FieldSpec &f : p.fields) {
                FormRow &row = m_rows[f.id];
                if (!row.label->text().isEmpty()) continue;
                row.label->setText(f.label);
                if (auto *sec = qobject_cast<SecretEdit *>(row.field)) sec->setAccessibleName(f.label);
                else row.field->setAccessibleName(f.label);
            }
        for (QLineEdit *e : {m_accountId, m_address, m_region, m_bucket})
            connect(e, &QLineEdit::textEdited, this, [this] { edited(); });
        for (SecretEdit *s : {m_accessKey, m_secretKey}) connect(s, &SecretEdit::textEdited, this, [this] { edited(); });

        m_problems = makeLabel(this, "storageProblems", Tone::Danger);
        m_keysNote = makeLabel(this, "storageKeysNote", Tone::Muted, tr1("Keys are kept in this computer's password store, never in a plain file."));
        m_help = makeLabel(this, "storageHelp", Tone::Muted);
        QFont u = m_help->font();
        u.setUnderline(true);
        m_help->setFont(u);
        body()->addWidget(m_problems);
        body()->addWidget(m_keysNote);
        body()->addWidget(m_help);
        body()->addStretch(1);
    }
    void refresh() override
    {
        const Service service = m->service();
        for (QPushButton *b : m_services) {
            const bool mine = (b == m_other) ? service == Service::Other : b->objectName() == QStringLiteral("service%1").arg(int(service));
            if (b == m_other) {
                QFont f = b->font();
                f.setBold(mine);
                b->setFont(f);
            } else {
                setChecked(b, mine);
            }
        }
        const Preset &p = preset(service);
        QHash<FieldId, FieldSpec> specs;
        for (const FieldSpec &f : p.fields) specs.insert(f.id, f);
        const StorageInput in = m->input();
        const QHash<FieldId, QString> values = {{FieldId::AccountId, in.accountId}, {FieldId::Region, in.region}, {FieldId::Address, in.address},
                                                {FieldId::Bucket, in.bucket}, {FieldId::AccessKey, in.accessKey}, {FieldId::SecretKey, in.secretKey}};
        for (auto it = m_rows.begin(); it != m_rows.end(); ++it) {
            const bool used = specs.contains(it.key());
            it->setVisible(used);
            if (!used) continue;
            const FieldSpec &spec = specs[it.key()];
            it->label->setText(spec.label);
            if (auto *s = qobject_cast<SecretEdit *>(it->field)) {
                s->setAccessibleName(spec.label);
                s->setPlaceholderText(spec.hint);
                s->setText(values.value(it.key()));
            } else {
                auto *e = qobject_cast<QLineEdit *>(it->field);
                e->setAccessibleName(spec.label);
                e->setPlaceholderText(spec.hint);
                setTextIfChanged(e, values.value(it.key()));
            }
        }
        // a sentence for a box only once something is typed in it (an empty box only keeps Continue off)
        QStringList said;
        const QHash<FieldId, QString> typedText = values;
        for (const StorageProblem &sp : m->storageCheck().problems)
            if (!typedText.value(sp.field).trimmed().isEmpty()) said << sp.message;
        m_problems->setText(said.join(QLatin1Char('\n')));
        m_problems->setVisible(!said.isEmpty());
        m_help->setText(p.helpLine);
        m_help->setVisible(!p.helpLine.isEmpty());
    }
    void clearSecretBoxes() override
    {
        m_accessKey->clear();
        m_secretKey->clear();
    }
    void focusFirst() override { m_services.first()->setFocus(); }

private:
    void edited()
    {
        StorageInput in;
        in.accountId = m_accountId->text();
        in.address = m_address->text();
        in.region = m_region->text();
        in.bucket = m_bucket->text();
        in.accessKey = m_accessKey->text();
        in.secretKey = m_secretKey->text();
        Q_EMIT typed();
        m->setInput(in);
    }
    QLabel *m_title, *m_problems, *m_keysNote, *m_help;
    QList<QPushButton *> m_services;
    QPushButton *m_other = nullptr;
    QLineEdit *m_accountId, *m_address, *m_region, *m_bucket;
    SecretEdit *m_accessKey, *m_secretKey;
    QHash<FieldId, FormRow> m_rows;
};

// ------------------------------------------------------------------------------------------------ Test

class TestPage : public SetupPage {
public:
    TestPage(SetupModel *model, SetupWindow::Hooks *h, QWidget *parent) : SetupPage(model, h, parent)
    {
        m_title = makeTitle();
        m_title->setObjectName(QStringLiteral("testTitle"));
        body()->addWidget(m_title);
        m_bar = new QProgressBar(this);
        m_bar->setObjectName(QStringLiteral("testProgress"));
        m_bar->setTextVisible(false);
        m_bar->setRange(0, 0);
        body()->addWidget(m_bar);
        m_summary = makeLabel(this, "testSummary");
        body()->addWidget(m_summary);
        m_card = new Card(this);
        m_card->setObjectName(QStringLiteral("testList"));
        m_rows = new QVBoxLayout(m_card);
        m_rows->setContentsMargins(0, 4, 0, 4);
        m_rows->setSpacing(0);
        body()->addWidget(m_card);
        m_notice = makeLabel(this, "testNotice");
        m_advice = makeLabel(this, "testAdvice", Tone::Muted);
        body()->addWidget(m_notice);
        body()->addWidget(m_advice);
        auto *row = new QHBoxLayout;
        m_retry = makeButton(this, "testRetry", tr1("Try Again"));
        row->addWidget(m_retry);
        row->addStretch(1);
        body()->addLayout(row);
        body()->addStretch(1);
        m_showAll = makeLink(nullptr, "showAll", QString());
        footer()->layout()->addWidget(m_showAll);
        connect(m_retry, &QPushButton::clicked, this, [this] { m->retryTest(); });
        connect(m_showAll, &QPushButton::clicked, this, [this] {
            m_all = !m_all;
            refresh();
        });
        connect(m, &SetupModel::testProgress, this, [this](int done, int total) {
            m_bar->setRange(0, total);
            m_bar->setValue(done);
        });
    }
    void refresh() override
    {
        const bool running = m->testRunning();
        const bool done = m->testDone();
        if (running && m_wasDone) m_bar->setRange(0, 0);   // a new run starts again with no number
        m_wasDone = done;
        if (running) m_all = false;
        const BucketOutcome o = m->testOutcome();
        m_title->setText(running ? tr1("Testing your bucket") : done ? o.headline : QString());
        m_bar->setVisible(running);
        m_summary->setText(m->testSummary());
        m_summary->setVisible(!m_summary->text().isEmpty());
        QList<BucketRow> rows;
        if (done) rows = (m_all && !o.all.isEmpty()) ? o.all : m->testRows();
        showRows(rows);
        m_card->setVisible(!rows.isEmpty());
        m_notice->setText(m->notice());
        m_notice->setVisible(done && !m->notice().isEmpty());
        const QString advice = preset(m->service()).advice;
        m_advice->setText(advice);
        m_advice->setVisible(done && o.usable && !advice.isEmpty());
        m_retry->setVisible(done && !m->canContinue());
        m_showAll->setVisible(done && !o.all.isEmpty());
        m_showAll->setText(m_all ? tr1("Show fewer checks") : QCoreApplication::translate("jd::SetupScreens", "Show all %n checks", nullptr, int(o.all.size())));
    }

private:
    void showRows(const QList<BucketRow> &rows)
    {
        QStringList key;
        for (const BucketRow &r : rows) key << QString::number(int(r.kind)) + r.text + QLatin1Char('\n') + r.whatToDo;
        const QString signature = key.join(QLatin1Char('\x1f'));
        if (signature == m_signature) return;
        m_signature = signature;
        clearLayout(m_rows);
        for (const BucketRow &r : rows) {
            auto *row = new QWidget(m_card);
            row->setObjectName(QStringLiteral("row"));
            auto *h = new QHBoxLayout(row);
            h->setContentsMargins(10, 7, 10, 7);
            h->setSpacing(10);
            h->addWidget(new Dot(r.kind, row), 0, Qt::AlignTop);
            auto *col = new QVBoxLayout;
            col->setSpacing(2);
            auto *text = new ToneLabel(r.text, Tone::Normal, row);
            text->setObjectName(QStringLiteral("rowText"));
            col->addWidget(text);
            if (!r.whatToDo.isEmpty()) {
                auto *todo = new ToneLabel(r.whatToDo, r.kind == BucketRow::Kind::Problem ? Tone::Danger : Tone::Muted, row);
                todo->setObjectName(QStringLiteral("rowWhatToDo"));
                col->addWidget(todo);
            }
            h->addLayout(col, 1);
            m_rows->addWidget(row);
        }
    }
    QLabel *m_title, *m_summary, *m_notice, *m_advice;
    QProgressBar *m_bar;
    Card *m_card;
    QVBoxLayout *m_rows;
    QPushButton *m_retry, *m_showAll;
    QString m_signature;
    bool m_all = false, m_wasDone = false;
};

// ------------------------------------------------------------------------------------------------ Encryption

class EncryptionPage : public SetupPage {
public:
    EncryptionPage(SetupModel *model, SetupWindow::Hooks *h, QWidget *parent) : SetupPage(model, h, parent)
    {
        m_title = makeTitle();
        m_title->setObjectName(QStringLiteral("encryptionTitle"));
        body()->addWidget(m_title);
        m_intro = makeLabel(this, "encryptionIntro");
        body()->addWidget(m_intro);
        auto *form = makeForm(this);
        m_passphrase = makeSecret(this, "passphrase");
        m_again = makeSecret(this, "passphraseAgain");
        m_entry = makeSecret(this, "recoveryEntry");
        m_passphraseRow = addRow(form, this, tr1("Passphrase"), m_passphrase);
        m_againRow = addRow(form, this, tr1("Type it again"), m_again);
        m_entryRow = addRow(form, this, tr1("Recovery key"), m_entry);
        body()->addLayout(form);
        m_recoveryLink = makeLink(this, "useRecoveryKey", QString());
        auto *linkRow = new QHBoxLayout;
        linkRow->addWidget(m_recoveryLink);
        linkRow->addStretch(1);
        body()->addLayout(linkRow);
        m_strength = makeLabel(this, "strength", Tone::Muted);
        m_mismatch = makeLabel(this, "mismatch", Tone::Danger);
        body()->addWidget(m_strength);
        body()->addWidget(m_mismatch);
        m_warning = new Card(this);
        m_warning->setObjectName(QStringLiteral("encryptionWarningCard"));
        m_warning->setDanger(true);
        auto *wl = new QVBoxLayout(m_warning);
        wl->setContentsMargins(12, 10, 12, 10);
        m_warningText = makeLabel(m_warning, "encryptionWarning");
        wl->addWidget(m_warningText);
        body()->addWidget(m_warning);
        m_busy = makeLabel(this, "encryptionBusy", Tone::Muted);
        body()->addWidget(m_busy);
        body()->addStretch(1);
        m_toggle = makeLink(nullptr, "encryptionToggle", QString());
        footer()->layout()->addWidget(m_toggle);
        connect(m_passphrase, &SecretEdit::textEdited, this, [this](const QString &t) {
            Q_EMIT typed();
            m->setPassphrase(t);
        });
        connect(m_again, &SecretEdit::textEdited, this, [this](const QString &t) {
            Q_EMIT typed();
            m->setPassphraseAgain(t);
        });
        connect(m_entry, &SecretEdit::textEdited, this, [this](const QString &t) {
            Q_EMIT typed();
            m->setRecoveryKeyEntry(t);
        });
        connect(m_toggle, &QPushButton::clicked, this, [this] { m->setEncryptionOn(!m->encryptionOn()); });
        connect(m_recoveryLink, &QPushButton::clicked, this, [this] { m->setUsingRecoveryKey(!m->usingRecoveryKey()); });
    }
    void refresh() override
    {
        const bool joining = m->joiningExisting();
        const bool recovery = joining && m->usingRecoveryKey();
        const bool encrypted = joining || m->encryptionOn();
        const bool working = m->busy();
        const PassphraseCheck check = m->passphraseCheck();
        if (joining) {
            m_title->setText(recovery ? tr1("Enter your recovery key") : tr1("Enter your passphrase"));
            m_intro->setText(recovery ? tr1("Enter the recovery key you saved when this drive was made.")
                                      : tr1("This drive is encrypted. Enter the passphrase that was chosen when it was made."));
        } else if (encrypted) {
            m_title->setText(tr1("Choose a passphrase"));
            m_intro->setText(tr1("Your files are scrambled on this computer before they are uploaded. The storage company cannot read your files, their names, or your folder names."));
        } else {
            m_title->setText(tr1("Set up without encryption"));
            m_intro->setText(QString());
        }
        m_intro->setVisible(!m_intro->text().isEmpty());
        m_passphraseRow.setVisible(encrypted && !recovery);
        m_againRow.setVisible(encrypted && !joining);
        m_entryRow.setVisible(recovery);
        setTextIfChanged(m_passphrase->lineEdit(), m->passphrase());
        m_passphrase->setEnabled(!working);
        m_again->setEnabled(!working);
        m_entry->setEnabled(!working);
        const bool choosing = encrypted && !joining;
        m_strength->setText(check.hint);
        m_strength->setVisible(choosing && !check.hint.isEmpty());
        m_mismatch->setText(check.mismatch);
        m_mismatch->setVisible(choosing && !check.mismatch.isEmpty());
        m_warning->setVisible(!joining);
        m_warningText->setText(encrypted ? tr1("If you lose both this passphrase and the recovery key from the next step, no one can recover your files. Not you, not the storage company, and not us.")
                                         : SetupModel::noEncryptionWarning());
        m_toggle->setVisible(!joining);
        m_toggle->setText(m->encryptionOn() ? tr1("Set up without encryption") : tr1("Use encryption"));
        m_toggle->setEnabled(!working);
        m_recoveryLink->setVisible(joining);
        m_recoveryLink->setText(recovery ? tr1("Use my passphrase instead") : tr1("I forgot it; use my recovery key"));
        m_recoveryLink->setEnabled(!working);
        m_busy->setText(working ? (joining ? tr1("Checking with your drive...") : tr1("Preparing your encryption. This takes a few seconds.")) : QString());
        m_busy->setVisible(working);
    }
    void clearSecretBoxes() override
    {
        m_passphrase->clear();
        m_again->clear();
        m_entry->clear();
    }
    void focusFirst() override
    {
        if (m_entry->isVisibleTo(this)) m_entry->setFocus();
        else if (m_passphrase->isVisibleTo(this)) m_passphrase->setFocus();
    }

private:
    QLabel *m_title, *m_intro, *m_strength, *m_mismatch, *m_warningText, *m_busy;
    SecretEdit *m_passphrase, *m_again, *m_entry;
    FormRow m_passphraseRow, m_againRow, m_entryRow;
    Card *m_warning;
    QPushButton *m_toggle, *m_recoveryLink;
};

// ------------------------------------------------------------------------------------------------ Recovery key

class RecoveryKeyPage : public SetupPage {
public:
    RecoveryKeyPage(SetupModel *model, SetupWindow::Hooks *h, QWidget *parent) : SetupPage(model, h, parent)
    {
        m_title = makeTitle();
        m_title->setText(tr1("Keep this recovery key somewhere safe"));
        body()->addWidget(m_title);
        body()->addWidget(makeLabel(this, "recoveryIntro", Tone::Normal,
                                    tr1("If you forget your passphrase, this key opens your drive. Keep it away from this computer: on paper, or in a password manager.")));
        auto *card = new Card(this);
        auto *cl = new QVBoxLayout(card);
        cl->setContentsMargins(14, 12, 14, 12);
        m_key = new QLabel(card);
        m_key->setObjectName(QStringLiteral("recoveryKey"));
        m_key->setTextFormat(Qt::PlainText);
        m_key->setAlignment(Qt::AlignCenter);
        QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        mono.setLetterSpacing(QFont::AbsoluteSpacing, 0.5);
        m_key->setFont(mono);
        m_key->setAccessibleName(tr1("Recovery key"));
        cl->addWidget(m_key);
        body()->addWidget(card);
        auto *row = new QHBoxLayout;
        m_print = makeButton(this, "print", tr1("Print"));
        m_save = makeButton(this, "save", tr1("Save as a File"));
        m_copy = makeButton(this, "copy", tr1("Copy"));
        row->addWidget(m_print);
        row->addWidget(m_save);
        row->addWidget(m_copy);
        row->addStretch(1);
        body()->addLayout(row);
        m_kept = new QCheckBox(tr1("I have printed or saved my recovery key"), this);
        m_kept->setObjectName(QStringLiteral("kept"));
        body()->addWidget(m_kept);
        body()->addStretch(1);
        connect(m_print, &QPushButton::clicked, this, [this] { m->requestPrintRecoveryKey(); });
        connect(m_save, &QPushButton::clicked, this, [this] { m->requestSaveRecoveryKey(); });
        connect(m_copy, &QPushButton::clicked, this, [this] { m->requestCopyRecoveryKey(); });
        connect(m_kept, &QCheckBox::clicked, this, [this](bool on) { m->setRecoveryKeyConfirmed(on); });
        connect(m, &SetupModel::printRecoveryKeyRequested, this, [this](const QString &doc) {
            if (hooks->print && hooks->print(doc)) m->recoveryKeyPrinted();
        });
        connect(m, &SetupModel::copyRecoveryKeyRequested, this, [this](const QString &text) {
            if (hooks->copy && hooks->copy(text)) m->recoveryKeyCopied();
        });
        connect(m, &SetupModel::saveRecoveryKeyRequested, this, [this](const QString &fileName, const QString &) { save(fileName); });
    }
    void refresh() override
    {
        const QString text = m->recoveryKeyLines().join(QLatin1Char('\n'));
        if (m_key->text() != text) m_key->setText(text);
        setChecked(m_kept, m->recoveryKeyConfirmed());
        const bool idle = !m->busy();
        for (QPushButton *b : {m_print, m_save, m_copy}) b->setEnabled(idle);
    }
    void clearSecretBoxes() override { m_key->clear(); }

private:
    void save(const QString &fileName)
    {
        if (!hooks->chooseSaveFile) return;
        const QString path = hooks->chooseSaveFile(fileName);
        if (path.isEmpty()) return;
        SaveResult r = m->saveRecoveryKeyTo(path, false);
        if (r == SaveResult::Exists && hooks->confirmReplace && hooks->confirmReplace(path)) r = m->saveRecoveryKeyTo(path, true);
    }
    QLabel *m_title, *m_key;
    QPushButton *m_print, *m_save, *m_copy;
    QCheckBox *m_kept;
};

// ------------------------------------------------------------------------------------------------ Folder

class FolderPage : public SetupPage {
public:
    FolderPage(SetupModel *model, SetupWindow::Hooks *h, QWidget *parent) : SetupPage(model, h, parent)
    {
        m_title = makeTitle();
        m_title->setText(tr1("Choose your JeffDrive folder"));
        body()->addWidget(m_title);
        body()->addWidget(makeLabel(this, "folderIntro", Tone::Normal, tr1("Files in this folder are kept in step with your drive.")));
        auto *form = makeForm(this);
        auto *holder = new QWidget(this);
        auto *hl = new QHBoxLayout(holder);
        hl->setContentsMargins(0, 0, 0, 0);
        m_folder = makeEdit(holder, "folder");
        m_choose = makeButton(holder, "chooseFolder", tr1("Choose..."));
        hl->addWidget(m_folder, 1);
        hl->addWidget(m_choose);
        addRow(form, this, tr1("Folder"), holder, m_folder);
        auto *label = form->itemAtPosition(0, 0)->widget();
        qobject_cast<QLabel *>(label)->setBuddy(m_folder);
        m_name = makeEdit(this, "computerName");
        addRow(form, this, tr1("Computer name"), m_name);
        body()->addLayout(form);
        m_problem = makeLabel(this, "folderProblem", Tone::Danger);
        m_note = makeLabel(this, "folderNote", Tone::Muted);
        m_busy = makeLabel(this, "folderBusy", Tone::Muted);
        body()->addWidget(m_problem);
        body()->addWidget(m_note);
        body()->addWidget(m_busy);
        body()->addStretch(1);
        m_join = makeButton(nullptr, "joinInstead", tr1("Join It Instead"));
        footer()->layout()->addWidget(m_join);
        connect(m_folder, &QLineEdit::textEdited, this, [this](const QString &t) {
            Q_EMIT typed();
            m->setFolder(t);
        });
        connect(m_name, &QLineEdit::textEdited, this, [this](const QString &t) {
            Q_EMIT typed();
            m->setComputerName(t);
        });
        connect(m_choose, &QPushButton::clicked, this, [this] {
            const QString chosen = hooks->chooseFolder ? hooks->chooseFolder(m->folder()) : QString();
            if (!chosen.isEmpty()) m->setFolder(chosen);
        });
        connect(m_join, &QPushButton::clicked, this, [this] { m->joinInstead(); });
    }
    void refresh() override
    {
        setTextIfChanged(m_folder, m->folder());
        setTextIfChanged(m_name, m->computerName());
        const bool working = m->busy();
        m_folder->setEnabled(!working);
        m_choose->setEnabled(!working);
        m_name->setEnabled(!working);
        const FolderCheck c = m->folderCheck();
        m_problem->setText(c.problem);
        m_problem->setVisible(!c.problem.isEmpty());
        m_note->setText(c.note);
        m_note->setVisible(!c.note.isEmpty());
        m_busy->setText(working ? tr1("Setting up your drive. Cancel stops this and takes back anything already done.") : QString());
        m_busy->setVisible(working);
        m_join->setVisible(m->canJoinInstead());
    }
    void focusFirst() override { m_folder->setFocus(); }

private:
    QLabel *m_title, *m_problem, *m_note, *m_busy;
    QLineEdit *m_folder, *m_name;
    QPushButton *m_choose, *m_join;
};

// ------------------------------------------------------------------------------------------------ Done

class DonePage : public SetupPage {
public:
    DonePage(SetupModel *model, SetupWindow::Hooks *h, QWidget *parent) : SetupPage(model, h, parent)
    {
        m_title = makeTitle();
        m_title->setObjectName(QStringLiteral("doneTitle"));
        m_title->setText(tr1("JeffDrive is running"));
        body()->addWidget(m_title);
        body()->addWidget(makeLabel(this, "doneBody", Tone::Normal, tr1("Look for the J in your tray.")));
        m_folder = makeLabel(this, "doneFolder", Tone::Muted);
        body()->addWidget(m_folder);
        body()->addStretch(1);
        m_open = makeButton(nullptr, "openFolder", tr1("Open Folder"));
        footer()->layout()->addWidget(m_open);
        connect(m_open, &QPushButton::clicked, this, [this] {
            if (hooks->openFolder) hooks->openFolder(m->result().folder);
        });
    }
    void refresh() override
    {
        const QString folder = m->result().folder;
        m_folder->setText(folder.isEmpty() ? QString() : tr1("Your folder is %1.").arg(folder));
        m_folder->setVisible(!folder.isEmpty());
        m_open->setEnabled(!folder.isEmpty());
    }

private:
    QLabel *m_title, *m_folder;
    QPushButton *m_open;
};

} // namespace

// ------------------------------------------------------------------------------------------------ the base, and the list of steps

SetupPage::SetupPage(SetupModel *model, SetupWindow::Hooks *h, QWidget *parent) : QWidget(parent), m(model), hooks(h)
{
    m_body = new QVBoxLayout(this);
    m_body->setContentsMargins(0, 0, 0, 0);
    m_body->setSpacing(16);
    m_footer = new QWidget;
    auto *fl = new QHBoxLayout(m_footer);
    fl->setContentsMargins(0, 0, 0, 0);
    fl->setSpacing(12);
    fl->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
}

QLabel *SetupPage::makeTitle()
{
    auto *l = new QLabel(this);
    l->setTextFormat(Qt::PlainText);
    l->setWordWrap(true);
    QFont f = l->font();
    f.setPixelSize(15);
    f.setBold(true);
    l->setFont(f);
    l->setObjectName(QStringLiteral("pageTitle"));
    return l;
}

SetupPage *makeSetupPage(SetupStep step, SetupModel *model, SetupWindow::Hooks *hooks, QWidget *parent)
{
    switch (step) {
    case SetupStep::Start: return new StartPage(model, hooks, parent);
    case SetupStep::Storage: return new StoragePage(model, hooks, parent);
    case SetupStep::Test: return new TestPage(model, hooks, parent);
    case SetupStep::Encryption: return new EncryptionPage(model, hooks, parent);
    case SetupStep::RecoveryKey: return new RecoveryKeyPage(model, hooks, parent);
    case SetupStep::Folder: return new FolderPage(model, hooks, parent);
    case SetupStep::Done: break;
    }
    return new DonePage(model, hooks, parent);
}

QLabel *makeProblemLabel(QWidget *parent)
{
    QLabel *l = makeLabel(parent, "problem", Tone::Danger);
    l->setAccessibleName(tr1("Problem"));
    return l;
}

namespace {
QString stepName(SetupStep s)
{
    switch (s) {
    case SetupStep::Start: return tr1("Start");
    case SetupStep::Storage: return tr1("Storage");
    case SetupStep::Test: return tr1("Test");
    case SetupStep::Encryption: return tr1("Encryption");
    case SetupStep::RecoveryKey: return tr1("Recovery key");
    case SetupStep::Folder: return tr1("Folder");
    case SetupStep::Done: return tr1("Done");
    }
    return QString();
}
} // namespace

StepList::StepList(SetupModel *model, QWidget *parent) : QWidget(parent), m(model)
{
    setFixedWidth(170);
    setAccessibleName(tr1("Setup steps"));
    setFocusPolicy(Qt::NoFocus);
}

QSize StepList::sizeHint() const { return QSize(170, 36 + int(SetupModel::allSteps().size()) * 25); }

void StepList::refresh()
{
    const QList<SetupStep> all = SetupModel::allSteps();
    setAccessibleDescription(tr1("Step %1 of %2: %3").arg(int(m->step()) + 1).arg(all.size()).arg(stepName(m->step())));
    update();
}

void StepList::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::StyleChange) update();
}

void StepList::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(rect(), jp::uiPanel());
    p.setPen(jp::uiLine());
    p.drawLine(width() - 1, 0, width() - 1, height());
    const QList<SetupStep> all = SetupModel::allSteps();
    const int now = int(m->step());
    int y = 18;
    for (int i = 0; i < all.size(); ++i, y += 25) {
        const SetupStep s = all.at(i);
        const bool applies = m->stepApplies(s);
        const bool isNow = i == now;
        const bool done = applies && i < now;
        const QRectF dot(14, y, 16, 16);
        if (done) {
            p.setPen(Qt::NoPen);
            p.setBrush(okColor());
            p.drawEllipse(dot);
            p.setPen(QPen(jp::uiWindow(), 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            QPainterPath tick;
            tick.moveTo(dot.left() + 4.2, dot.top() + 8.4);
            tick.lineTo(dot.left() + 7, dot.top() + 11);
            tick.lineTo(dot.left() + 11.8, dot.top() + 5.4);
            p.setBrush(Qt::NoBrush);
            p.drawPath(tick);
        } else if (isNow) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(jp::uiAccent(), 4.5));
            p.drawEllipse(dot.adjusted(2.25, 2.25, -2.25, -2.25));
        } else {
            QColor c = jp::uiMuted();
            c.setAlphaF(applies ? 0.7 : 0.35);
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(c, 1.5));
            p.drawEllipse(dot.adjusted(0.75, 0.75, -0.75, -0.75));
        }
        QFont f = font();
        f.setBold(isNow);
        p.setFont(f);
        p.setPen(isNow || done ? jp::uiText() : jp::uiMuted());
        p.drawText(QRectF(38, y - 2, width() - 46, 20), Qt::AlignVCenter | Qt::AlignLeft, stepName(s));
    }
}

} // namespace jd
