#include "aboutpage.h"

#include "pagekit.h"

#include "app/icons.h"

#include <QApplication>
#include <QClipboard>
#include <QEvent>
#include <QFile>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSysInfo>
#include <QTreeWidget>
#include <QVBoxLayout>

// (a static library's resources are linked in by name, from the global namespace)
static void initAboutResources() { Q_INIT_RESOURCE(app); }

namespace jd {

namespace {

QString resourceText(const QString &file)
{
    initAboutResources();
    QFile f(QStringLiteral(":/licenses/") + file);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

QString systemName()
{
    const QString kernel = QSysInfo::kernelType();
    if (kernel == QLatin1String("linux")) return QStringLiteral("Linux");
    if (kernel == QLatin1String("winnt")) return QStringLiteral("Windows");
    if (kernel == QLatin1String("darwin")) return QStringLiteral("macOS");
    return kernel;
}

QString thisSystem()
{
    const QString kernel = QSysInfo::kernelType();
    return kernel == QLatin1String("winnt") ? QStringLiteral("windows") : kernel == QLatin1String("darwin") ? QStringLiteral("macos") : kernel;
}

} // namespace

bool Component::shipsHere() const { return platforms.isEmpty() || platforms.contains(thisSystem()); }

QList<Component> aboutComponents(QString *problem)
{
    auto fail = [&](const QString &why) {
        if (problem) *problem = why;
        return QList<Component>();
    };
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(resourceText(QStringLiteral("manifest.json")).toUtf8(), &err);
    if (doc.isNull()) return fail(QStringLiteral("manifest.json: ") + err.errorString());
    QList<Component> all;
    for (const QJsonValue &v : doc.object().value(QLatin1String("components")).toArray()) {
        const QJsonObject o = v.toObject();
        Component c;
        c.id = o.value(QLatin1String("id")).toString();
        c.name = o.value(QLatin1String("name")).toString();
        c.version = o.value(QLatin1String("version")).toString();
        if (c.version == QLatin1String("@QT@")) c.version = QStringLiteral(QT_VERSION_STR);
        c.license = o.value(QLatin1String("license")).toString();
        c.textFile = o.value(QLatin1String("text")).toString();
        c.fetch = o.value(QLatin1String("fetch")).toString();
        c.versionVar = o.value(QLatin1String("versionVar")).toString();
        for (const QJsonValue &p : o.value(QLatin1String("platforms")).toArray()) c.platforms << p.toString();
        for (const QJsonValue &m : o.value(QLatin1String("modules")).toArray()) c.modules << m.toString();
        if (c.id.isEmpty() || c.name.isEmpty()) return fail(QStringLiteral("manifest.json: a component has no id or name"));
        all << c;
    }
    if (problem) problem->clear();
    return all;
}

QString componentText(const Component &c) { return c.textFile.isEmpty() ? QString() : resourceText(c.textFile); }

QString repositoryLicenseText() { return resourceText(QStringLiteral("LICENSE")); }

AboutPage::AboutPage(QWidget *parent) : QWidget(parent)
{
    onWindowColor(this);
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(32, 28, 32, 0);
    outer->setSpacing(10);
    outer->addWidget(titleLabel(tr("About"), this, 20));

    auto *scroll = new QScrollArea(this);
    scroll->setObjectName(QStringLiteral("aboutScroll"));
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->viewport()->setAutoFillBackground(false);
    scroll->setAccessibleName(tr("About JeffDrive"));
    outer->addWidget(scroll, 1);
    auto *content = new QWidget;
    content->setAutoFillBackground(false);
    scroll->setWidget(content);
    auto *v = new QVBoxLayout(content);
    v->setContentsMargins(0, 8, 14, 24);
    v->setSpacing(10);

    // the version, and what a support request needs
    auto *card = new Card(content);
    auto *cl = new QHBoxLayout(card);
    cl->setContentsMargins(16, 14, 16, 14);
    auto *lines = new QVBoxLayout;
    lines->setSpacing(2);
    QLabel *ver = plainLabel(versionLine(), card, "aboutVersion");
    QFont f = ver->font();
    f.setPixelSize(16);
    f.setWeight(QFont::DemiBold);
    ver->setFont(f);
    QLabel *sys = plainLabel(systemLine(), card, "aboutSystem");
    m_muted << sys;
    lines->addWidget(ver);
    lines->addWidget(sys);
    cl->addLayout(lines, 1);
    auto *copy = new QPushButton(tr("Copy"), card);
    copy->setObjectName(QStringLiteral("aboutCopy"));
    copy->setAccessibleName(tr("Copy the version information"));
    copy->setToolTip(tr("Copy the version information, to paste into a support request"));
    connect(copy, &QPushButton::clicked, this, [ver, sys] { QApplication::clipboard()->setText(ver->text() + QLatin1Char('\n') + sys->text()); });
    cl->addWidget(copy, 0, Qt::AlignVCenter);
    v->addWidget(card);

    // the license
    v->addSpacing(8);
    v->addWidget(sectionHeading(tr("License"), content, "aboutLicenseHeading"));
    v->addWidget(plainLabel(tr("JeffDrive is free software under the GNU General Public License, version 3."), content, "aboutLicenseSentence"));
    auto *license = new QPlainTextEdit(content);
    license->setObjectName(QStringLiteral("aboutLicenseText"));
    license->setReadOnly(true);
    license->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    license->setAccessibleName(tr("License text"));
    license->setPlainText(repositoryLicenseText());
    license->setFixedHeight(220);
    v->addWidget(license);

    // the parts made by others
    v->addSpacing(8);
    v->addWidget(sectionHeading(tr("Open-source parts"), content, "aboutPartsHeading"));
    QLabel *intro = plainLabel(tr("JeffDrive is built from the parts below. Select one to read its license."), content, "aboutPartsIntro");
    m_muted << intro;
    v->addWidget(intro);
    auto *tree = new QTreeWidget(content);
    tree->setObjectName(QStringLiteral("aboutParts"));
    tree->setAccessibleName(tr("Open-source parts"));
    tree->setColumnCount(3);
    tree->setHeaderLabels({tr("Name"), tr("Version"), tr("License")});
    tree->setRootIsDecorated(false);
    tree->setUniformRowHeights(true);
    tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tree->header()->setStretchLastSection(false);
    tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    tree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    for (const Component &c : aboutComponents()) {
        if (!c.shipsHere()) continue;
        auto *item = new QTreeWidgetItem(tree, QStringList{c.name, c.version, c.license});
        item->setData(0, Qt::UserRole, c.id);
    }
    tree->setFixedHeight(qMax(110, tree->header()->sizeHint().height() + 8 + tree->topLevelItemCount() * 26));
    v->addWidget(tree);
    auto *text = new QPlainTextEdit(content);
    text->setObjectName(QStringLiteral("aboutPartText"));
    text->setReadOnly(true);
    text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    text->setAccessibleName(tr("License text of the selected part"));
    text->setPlaceholderText(tr("The license of the selected part is shown here."));
    text->setFixedHeight(220);
    v->addWidget(text);
    v->addStretch(1);
    connect(tree, &QTreeWidget::currentItemChanged, this, [text](QTreeWidgetItem *now) {
        QString shown;
        if (now) {
            const QString id = now->data(0, Qt::UserRole).toString();
            for (const Component &c : aboutComponents())
                if (c.id == id) shown = componentText(c);
        }
        text->setPlainText(shown);
    });
    recolor();
}

QString AboutPage::versionLine() { return tr("JeffDrive %1").arg(QCoreApplication::applicationVersion()); }

QString AboutPage::systemLine() { return tr("Qt %1 on %2 %3").arg(QStringLiteral(QT_VERSION_STR), systemName(), QSysInfo::buildCpuArchitecture()); }

void AboutPage::selectComponent(const QString &id)
{
    auto *tree = findChild<QTreeWidget *>(QStringLiteral("aboutParts"));
    for (int i = 0; tree && i < tree->topLevelItemCount(); ++i)
        if (tree->topLevelItem(i)->data(0, Qt::UserRole).toString() == id) tree->setCurrentItem(tree->topLevelItem(i));
}

void AboutPage::recolor()
{
    onWindowColor(this);
    if (auto *s = findChild<QScrollArea *>(QStringLiteral("aboutScroll")))
        if (s->widget()) onWindowColor(s->widget());
    for (QWidget *w : m_muted) setColor(w, jp::uiMuted());
}

void AboutPage::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    recolor();
}

void AboutPage::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange) {
        if (m_recoloring) return;
        m_recoloring = true;
        recolor();
        m_recoloring = false;
    }
}

} // namespace jd
