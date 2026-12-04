#pragma once
// Every test class registers itself here; main.cpp runs them all in one program.

#include <QDir>
#include <QObject>
#include <QString>
#include <filesystem>
#include <functional>
#include <system_error>
#include <vector>

namespace jdtest {
using Maker = std::function<QObject *()>;
std::vector<Maker> &registry();
struct Registrar {
    explicit Registrar(Maker m) { registry().push_back(std::move(m)); }
};
} // namespace jdtest

#define JD_TEST(Class) static jdtest::Registrar registrar_##Class([] { return static_cast<QObject *>(new Class); })

namespace jdtest {
// A real symbolic link to a folder or file (QFile::link makes a .lnk shortcut file on Windows, which is no link at all to the
// system). Windows lets only some people make one: false, with `why` saying what the system answered, when it cannot be made.
inline bool makeLink(const QString &target, const QString &link, QString *why = nullptr)
{
    std::error_code ec;
    const std::filesystem::path t = std::filesystem::u8path(QDir::toNativeSeparators(target).toStdString());
    const std::filesystem::path l = std::filesystem::u8path(QDir::toNativeSeparators(link).toStdString());
    if (std::filesystem::is_directory(t, ec)) std::filesystem::create_directory_symlink(t, l, ec);
    else std::filesystem::create_symlink(t, l, ec);
    if (ec && why) *why = QString::fromStdString(ec.message());
    return !ec;
}
} // namespace jdtest
