#include "sharepage.h"

#include "pagekit.h"

#include "app/icons.h"
#include "app/plaintext.h"

#include <QClipboard>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

namespace jd {

namespace {

QString say(const char *text) { return QCoreApplication::translate("jd::SharePage", text); }

QPushButton *makeButton(QWidget *parent, const char *name, const QString &text, const QString &accessible, bool primary = false)
{
    auto *b = new QPushButton(text, parent);
    b->setObjectName(QLatin1String(name));
    b->setAccessibleName(accessible);
    b->setAutoDefault(false);
    if (primary) b->setProperty("primary", true);
    return b;
}

}   // namespace

SharePage::SharePage(QWidget *parent) : QWidget(parent)
{
    onWindowColor(this);
    setFocusPolicy(Qt::NoFocus);
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(32, 28, 32, 28);
    v->setSpacing(10);
    v->addWidget(titleLabel(say("Share Links"), this, 20));

    m_intro = plainLabel(say("Make a link to one file in your JeffDrive folder, so you can send it to someone."), this, "shareIntro");
    addMuted(m_intro);
    v->addWidget(m_intro);
    m_notConnected = plainLabel(ShareModel::problemSentence(ShareProblemKind::NotConnected), this, "notConnected");
    v->addWidget(m_notConnected);

    auto *top = new QHBoxLayout;
    top->setSpacing(10);
    m_share = makeButton(this, "shareFile", say("Share a File"), say("Share a File"), true);
    m_refresh = makeButton(this, "refreshShares", say("Refresh"), say("Refresh the list of links"));
    top->addWidget(m_share);
    top->addWidget(m_refresh);
    top->addStretch(1);
    v->addLayout(top);

    // The panel after a file is chosen
    m_createCard = new Card(this);
    m_createCard->setObjectName(QStringLiteral("createCard"));
    auto *cv = new QVBoxLayout(m_createCard);
    cv->setContentsMargins(14, 12, 14, 12);
    cv->setSpacing(8);
    m_createName = new ElidedLabel(m_createCard);
    m_createName->setObjectName(QStringLiteral("createFileName"));
    QFont bold = m_createName->font();
    bold.setWeight(QFont::DemiBold);
    m_createName->setFont(bold);
    m_lifetimeLabel = plainLabel(say("Link expires after"), m_createCard, "lifetimeLabel");
    m_lifetimeLabel->setWordWrap(false);
    m_lifetimeBox = new QComboBox(m_createCard);
    m_lifetimeBox->setObjectName(QStringLiteral("lifetimeBox"));
    m_lifetimeBox->setAccessibleName(say("How long until the link expires"));
    for (const ShareLifetime l : ShareModel::lifetimes()) m_lifetimeBox->addItem(ShareModel::lifetimeLabel(l), int(l));
    auto *lifeRow = new QHBoxLayout;
    lifeRow->setSpacing(10);
    lifeRow->addWidget(m_lifetimeLabel);
    lifeRow->addWidget(m_lifetimeBox);
    lifeRow->addStretch(1);
    m_warning = plainLabel(QCoreApplication::translate("jd::SharePage",
                               "Anyone who has the link can open this file until the link expires. The shared copy is not encrypted. Your other files stay encrypted."),
                           m_createCard, "shareWarning");
    QFont wf = m_warning->font();
    wf.setWeight(QFont::DemiBold);
    m_warning->setFont(wf);
    m_createProblem = plainLabel(QString(), m_createCard, "createProblem");
    addDanger(m_createProblem);
    m_createProblem->hide();
    m_cancelCreate = makeButton(m_createCard, "cancelCreate", say("Cancel"), say("Cancel"));
    m_create = makeButton(m_createCard, "createLink", say("Create Link"), say("Create Link"), true);
    m_create->setDefault(true);
    auto *cb = new QHBoxLayout;
    cb->addStretch(1);
    cb->addWidget(m_cancelCreate);
    cb->addWidget(m_create);
    cv->addWidget(m_createName);
    cv->addLayout(lifeRow);
    cv->addWidget(m_warning);
    cv->addWidget(m_createProblem);
    cv->addLayout(cb);
    v->addWidget(m_createCard);

    // The file going up
    m_progressCard = new Card(this);
    m_progressCard->setObjectName(QStringLiteral("progressCard"));
    auto *pv = new QVBoxLayout(m_progressCard);
    pv->setContentsMargins(14, 12, 14, 12);
    pv->setSpacing(6);
    m_headline = plainLabel(say("Sending the file…"), m_progressCard, "shareHeadline");
    m_headline->setFont(bold);
    m_bar = new QProgressBar(m_progressCard);
    m_bar->setObjectName(QStringLiteral("shareProgress"));
    m_bar->setAccessibleName(say("Sending the file…"));
    m_bar->setTextVisible(false);
    m_bar->setFixedHeight(8);
    m_bar->setRange(0, 0);
    m_sendName = new ElidedLabel(m_progressCard);
    m_sendName->setObjectName(QStringLiteral("sendFileName"));
    m_cancelShare = makeButton(m_progressCard, "cancelShare", say("Cancel"), say("Cancel"));
    auto *sb = new QHBoxLayout;
    sb->addStretch(1);
    sb->addWidget(m_cancelShare);
    pv->addWidget(m_headline);
    pv->addWidget(m_bar);
    pv->addWidget(m_sendName);
    pv->addLayout(sb);
    v->addWidget(m_progressCard);

    // The link
    m_readyCard = new Card(this);
    m_readyCard->setObjectName(QStringLiteral("readyCard"));
    auto *rv = new QVBoxLayout(m_readyCard);
    rv->setContentsMargins(14, 12, 14, 12);
    rv->setSpacing(6);
    m_readyHead = plainLabel(say("Your link is ready."), m_readyCard, "readyHeadline");
    m_readyHead->setFont(bold);
    m_readyName = new ElidedLabel(m_readyCard);
    m_readyName->setObjectName(QStringLiteral("readyFileName"));
    m_readyExpires = plainLabel(QString(), m_readyCard, "readyExpires");
    addMuted(m_readyExpires);
    m_linkField = new QLineEdit(m_readyCard);
    m_linkField->setObjectName(QStringLiteral("shareLink"));
    m_linkField->setReadOnly(true);
    m_linkField->setAccessibleName(say("Your link"));
    m_copied = plainLabel(QString(), m_readyCard, "readyCopied");
    addMuted(m_copied);
    m_copied->hide();
    m_done = makeButton(m_readyCard, "doneShare", say("Done"), say("Done"));
    m_copyReady = makeButton(m_readyCard, "copyReadyLink", say("Copy Link"), say("Copy Link"), true);
    auto *rb = new QHBoxLayout;
    rb->addStretch(1);
    rb->addWidget(m_done);
    rb->addWidget(m_copyReady);
    rv->addWidget(m_readyHead);
    rv->addWidget(m_readyName);
    rv->addWidget(m_readyExpires);
    rv->addWidget(m_linkField);
    rv->addWidget(m_copied);
    rv->addLayout(rb);
    v->addWidget(m_readyCard);

    // The list
    m_listHeading = sectionHeading(say("Your links"), this, "linksHeading");
    v->addWidget(m_listHeading);
    m_note = plainLabel(QString(), this, "listNote");
    addMuted(m_note);
    m_message = plainLabel(QString(), this, "listMessage");
    addMuted(m_message);
    m_message->hide();
    m_listProblem = plainLabel(QString(), this, "listProblem");
    addDanger(m_listProblem);
    m_listProblem->hide();
    m_empty = plainLabel(say("No links yet. Choose Share a File to make one."), this, "emptyList");
    addMuted(m_empty);
    m_loading = plainLabel(say("Loading your links…"), this, "loadingList");
    addMuted(m_loading);
    m_rowsCard = new Card(this);
    m_rowsCard->setObjectName(QStringLiteral("rowsCard"));
    m_rowsLayout = new QVBoxLayout(m_rowsCard);
    m_rowsLayout->setContentsMargins(0, 0, 0, 0);
    m_rowsLayout->setSpacing(0);
    v->addWidget(m_note);
    v->addWidget(m_message);
    v->addWidget(m_listProblem);
    v->addWidget(m_empty);
    v->addWidget(m_loading);
    v->addWidget(m_rowsCard);
    v->addStretch(1);

    setTabOrder(m_share, m_refresh);
    setTabOrder(m_refresh, m_lifetimeBox);
    setTabOrder(m_lifetimeBox, m_cancelCreate);
    setTabOrder(m_cancelCreate, m_create);
    setTabOrder(m_create, m_cancelShare);
    setTabOrder(m_cancelShare, m_linkField);
    setTabOrder(m_linkField, m_done);
    setTabOrder(m_done, m_copyReady);

    connect(m_share, &QPushButton::clicked, this, [this] { startShare(); });
    connect(m_refresh, &QPushButton::clicked, this, [this] {
        if (m_model) m_model->refresh();
    });
    connect(m_create, &QPushButton::clicked, this, [this] { createLink(); });
    connect(m_cancelCreate, &QPushButton::clicked, this, [this] { cancelCreate(); });
    connect(m_cancelShare, &QPushButton::clicked, this, [this] {
        if (!m_model) return;
        m_cancelShare->setEnabled(false);
        m_model->cancelShare();
    });
    connect(m_copyReady, &QPushButton::clicked, this, [this] {
        copyToClipboard(m_link);
        m_copied->setText(say("Link copied."));
        m_copied->show();
    });
    connect(m_done, &QPushButton::clicked, this, [this] {
        forgetLink();
        showStep(Step::Idle);
    });
    connect(m_lifetimeBox, &QComboBox::currentIndexChanged, this, [this](int i) {
        if (i >= 0) m_lifetime = ShareLifetime(m_lifetimeBox->itemData(i).toInt());
    });
    m_built = true;
    showStep(Step::Idle);
    sync();
}

void SharePage::addMuted(QLabel *l)
{
    setColor(l, jp::uiMuted());
    m_muted << l;
}

void SharePage::addDanger(QLabel *l)
{
    setColor(l, jp::uiDanger());
    m_danger << l;
}

void SharePage::recolor()
{
    onWindowColor(this);
    recolorParts();
}

void SharePage::recolorParts()
{
    for (QLabel *l : m_muted) setColor(l, jp::uiMuted());
    for (QLabel *l : m_danger) setColor(l, jp::uiDanger());
    for (const RowWidgets &r : m_rows) setColor(r.expires, jp::uiMuted());
    for (QWidget *w : m_separators) {
        QPalette pal = w->palette();
        pal.setColor(QPalette::Window, jp::uiLine());
        w->setPalette(pal);
    }
}

void SharePage::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange) {
        if (m_applying || !m_built) return;
        m_applying = true;
        recolor();
        m_applying = false;
    }
}

void SharePage::keyPressEvent(QKeyEvent *e)
{
    if (m_step == Step::Create && e->key() == Qt::Key_Escape) {
        cancelCreate();
        e->accept();
        return;
    }
    QWidget::keyPressEvent(e);
}

void SharePage::setProblem(QLabel *l, const ShareProblem &p)
{
    l->setText(p.sentence);
    l->setVisible(!p.sentence.isEmpty());
}

void SharePage::clearMessages()
{
    m_createProblem->hide();
    m_listProblem->hide();
    m_message->hide();
}

void SharePage::forgetLink()
{
    m_link.clear();
    m_linkField->clear();
}

void SharePage::setModel(ShareModel *model)
{
    if (m_model) disconnect(m_model, nullptr, this, nullptr);
    if (m_question) m_question->close();   // (a question about a row of the old list)
    m_model = model;
    forgetLink();
    m_path.clear();
    clearMessages();
    showStep(Step::Idle);
    if (model) {
        connect(model, &ShareModel::shareStarted, this, [this] {
            m_bar->setRange(0, 0);
            showStep(Step::Sending);
        });
        connect(model, &ShareModel::shareProgress, this, [this](const ShareProgress &p) {
            if (p.total <= 0) return;
            m_bar->setRange(0, 1000);
            m_bar->setValue(int(qBound<qint64>(0, p.sent * 1000 / p.total, qint64(1000))));
        });
        connect(model, &ShareModel::shareFinished, this, [this](const ShareReady &made) { showReady(made); });
        connect(model, &ShareModel::shareFailed, this, [this](const ShareProblem &p) {
            showStep(Step::Create);   // (the file is still chosen: it can be tried again)
            setProblem(m_createProblem, p);
        });
        connect(model, &ShareModel::shareCancelled, this, [this] {
            m_path.clear();
            showStep(Step::Idle);
            m_message->setText(say("Canceled. No link was made."));
            m_message->show();
        });
        connect(model, &ShareModel::sharingChanged, this, [this] { sync(); });
        connect(model, &ShareModel::rowsChanged, this, [this] { syncRows(); });
        connect(model, &ShareModel::loadingChanged, this, [this] { syncList(); });
        connect(model, &ShareModel::listFailed, this, [this](const ShareProblem &p) { setProblem(m_listProblem, p); });
        connect(model, &ShareModel::linkReady, this, [this](const ShareReady &made) {
            copyToClipboard(made.link);
            m_listProblem->hide();
            m_message->setText(say("Link copied."));
            m_message->show();
        });
        connect(model, &ShareModel::linkFailed, this, [this](const ShareProblem &p) { setProblem(m_listProblem, p); });
        connect(model, &ShareModel::stopFailed, this, [this](const ShareProblem &p) { setProblem(m_listProblem, p); });
        connect(model, &ShareModel::stopped, this, [this](const QString &name) {
            m_listProblem->hide();
            m_message->setText(say("Stopped sharing “%1”.").arg(name));
            m_message->show();
        });
        if (model->sharing()) showStep(Step::Sending);
        model->refresh();
    }
    sync();
    syncRows();
}

void SharePage::setDriveFolder(const QString &folder) { m_driveFolder = QDir::cleanPath(folder); }

void SharePage::sync()
{
    if (!m_built) return;
    const bool on = m_model;
    const bool busy = on && m_model->sharing();
    m_notConnected->setVisible(!on);
    m_intro->setVisible(on);
    m_share->setEnabled(on && !busy);
    m_refresh->setVisible(on);
    m_refresh->setEnabled(on && !m_model->loading());
    m_listHeading->setVisible(on);
    showStep(m_step);
    syncList();
}

void SharePage::showStep(Step step)
{
    if (!m_built) return;
    if (!m_model) step = Step::Idle;
    m_step = step;
    m_createCard->setVisible(step == Step::Create);
    m_progressCard->setVisible(step == Step::Sending);
    m_readyCard->setVisible(step == Step::Ready);
    if (step == Step::Create) {
        m_createName->setFullText(QFileInfo(m_path).fileName());
        m_create->setFocus();
    } else {
        m_createProblem->hide();
    }
    if (step == Step::Sending) {
        m_sendName->setFullText(QFileInfo(m_path).fileName());
        m_cancelShare->setEnabled(true);
    }
    if (step != Step::Ready) m_copied->hide();
    if (m_model) {
        m_share->setEnabled(!m_model->sharing());
    }
}

void SharePage::startShare()
{
    if (!m_model || m_model->sharing() || m_step == Step::Sending) return;
    const QString start = m_driveFolder;
    const QString path = chooseFile ? chooseFile(start) : QFileDialog::getOpenFileName(this, say("Choose a File to Share"), start);
    if (path.isEmpty() || !m_model) return;   // (nothing chosen: the page stays as it was)
    clearMessages();
    forgetLink();
    m_path = path;
    m_lifetimeBox->setCurrentIndex(ShareModel::kDefaultLifetimeIndex);
    m_lifetime = ShareModel::defaultLifetime();
    showStep(Step::Create);
}

void SharePage::cancelCreate()
{
    m_path.clear();
    showStep(Step::Idle);
    m_share->setFocus();
}

void SharePage::createLink()
{
    if (!m_model || m_step != Step::Create) return;
    m_createProblem->hide();
    const ShareProblem p = m_model->share(m_path, m_lifetime);
    if (!p.ok()) {   // refused before anything was sent
        setProblem(m_createProblem, p);
        return;
    }
    m_bar->setRange(0, 0);
    showStep(Step::Sending);
}

void SharePage::showReady(const ShareReady &made)
{
    m_link = made.link;
    m_linkField->setText(made.link);
    m_linkField->setCursorPosition(0);
    m_readyName->setFullText(made.name);
    m_readyExpires->setText(ShareModel::expiresText(made.expiry, made.expiry.addSecs(-ShareModel::lifetimeSeconds(m_lifetime))));
    m_copied->hide();
    showStep(Step::Ready);
    m_copyReady->setFocus();
}

void SharePage::copyToClipboard(const QString &link)
{
    if (QClipboard *c = QGuiApplication::clipboard()) c->setText(link);   // (not the clipboard guard: the link is copied to be pasted)
}

void SharePage::askToStop(const QString &key, const QString &name)
{
    if (m_question || !m_model) return;
    auto *box = new QMessageBox(QMessageBox::Warning, say("Stop Sharing"),
                                say("Stop sharing “%1”? Its link will stop working right away. The file in your JeffDrive folder is not changed.").arg(name),
                                QMessageBox::NoButton, this);
    m_question = box;
    box->setObjectName(QStringLiteral("stopQuestion"));
    box->setTextFormat(Qt::PlainText);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setWindowModality(Qt::WindowModal);
    QPushButton *cancel = box->addButton(say("Cancel"), QMessageBox::ActionRole);
    QPushButton *go = box->addButton(say("Stop Sharing"), QMessageBox::ActionRole);
    cancel->setObjectName(QStringLiteral("stopCancel"));
    go->setObjectName(QStringLiteral("stopConfirm"));
    box->setDefaultButton(cancel);
    box->setEscapeButton(cancel);
    // (the share's key was taken before the question: the list may change while it is open)
    connect(go, &QPushButton::clicked, this, [this, key] {
        if (!m_model) return;
        const ShareProblem p = m_model->stop(key);
        setProblem(m_listProblem, p);
        if (p.ok()) m_message->hide();
    });
    box->open();
}

void SharePage::syncList()
{
    if (!m_built) return;
    const bool on = m_model;
    const bool loaded = on && m_model->loaded();
    const bool loading = on && m_model->loading();
    const bool any = on && !m_rows.isEmpty();
    m_refresh->setEnabled(on && !loading);
    m_loading->setVisible(on && !any && (loading || !loaded));
    m_empty->setVisible(on && loaded && !loading && !any);
    m_rowsCard->setVisible(any);
    QStringList notes;
    if (on && (m_model->truncated() || m_model->rowCount() > kMaxRows)) notes << say("Some links are not shown.");
    if (on && m_model->skipped() > 0) notes << say("Some other files in the shared area were left alone.");
    m_note->setText(notes.join(QLatin1Char(' ')));
    m_note->setVisible(!notes.isEmpty());
}

void SharePage::syncRows()
{
    if (!m_built) return;
    QVector<ShareRow> rows;
    if (m_model) rows = m_model->rows().mid(0, kMaxRows);
    bool same = rows.size() == m_rows.size();
    for (int i = 0; same && i < rows.size(); ++i) {
        const ShareRow &r = rows.at(i);
        same = m_rows.at(i).key == r.key && m_rows.at(i).expired == (r.state == ShareRow::State::Expired);
    }
    if (same) {   // the same rows: only their words change (the focus stays where it is)
        for (int i = 0; i < rows.size(); ++i) {
            m_rows[i].name->setFullText(rows.at(i).name);
            m_rows[i].expires->setText(rows.at(i).expiresText);
        }
    } else {
        for (const RowWidgets &r : m_rows) {
            r.widget->hide();
            r.widget->deleteLater();
        }
        m_rows.clear();
        for (QWidget *w : m_separators) {
            w->hide();
            w->deleteLater();
        }
        m_separators.clear();
        for (int i = 0; i < rows.size(); ++i) {
            const ShareRow &row = rows.at(i);
            if (i > 0) {
                auto *sep = new QWidget(m_rowsCard);
                sep->setFixedHeight(1);
                sep->setAutoFillBackground(true);
                m_rowsLayout->addWidget(sep);
                m_separators << sep;
            }
            RowWidgets r;
            r.key = row.key;
            r.expired = row.state == ShareRow::State::Expired;
            r.widget = new QWidget(m_rowsCard);
            r.widget->setObjectName(QStringLiteral("shareRow"));
            r.widget->setProperty("expired", row.state == ShareRow::State::Expired);
            auto *h = new QHBoxLayout(r.widget);
            h->setContentsMargins(14, 8, 14, 8);
            h->setSpacing(10);
            r.name = new ElidedLabel(r.widget);
            r.name->setObjectName(QStringLiteral("rowName"));
            r.name->setFullText(row.name);
            r.expires = plainLabel(row.expiresText, r.widget, "rowExpires");
            r.expires->setWordWrap(false);
            setColor(r.expires, jp::uiMuted());
            r.copy = makeButton(r.widget, "copyLink", say("Copy Link"), say("Copy the link for %1").arg(row.name));
            r.stop = makeButton(r.widget, "stopSharing", say("Stop Sharing"), say("Stop sharing %1").arg(row.name));
            r.copy->setVisible(row.state == ShareRow::State::Live);
            h->addWidget(r.name, 1);
            h->addWidget(r.expires);
            h->addWidget(r.copy);
            h->addWidget(r.stop);
            const QString key = row.key;   // (the row is found by its key, never by its place)
            const QString name = row.name;
            connect(r.copy, &QPushButton::clicked, this, [this, key] {
                if (!m_model) return;
                m_message->hide();
                setProblem(m_listProblem, m_model->copyLink(key));
            });
            connect(r.stop, &QPushButton::clicked, this, [this, key, name] { askToStop(key, name); });
            m_rowsLayout->addWidget(r.widget);
            m_rows << r;
        }
        recolorParts();
    }
    syncList();
}

} // namespace jd
