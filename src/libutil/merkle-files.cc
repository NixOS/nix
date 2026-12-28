#include "nix/util/merkle-files.hh"
#include "nix/util/error.hh"
#include "nix/util/util.hh"

namespace nix::merkle {

Mode parseMode(std::string_view name)
{
    if (name == "directory")
        return Mode::Directory;
    else if (name == "regular")
        return Mode::Regular;
    else if (name == "executable")
        return Mode::Executable;
    else if (name == "symlink")
        return Mode::Symlink;
    else
        throw UsageError("Unknown file type '%s', expect `directory`, `regular`, `executable`, or `symlink`", name);
}

std::string_view renderMode(Mode mode)
{
    switch (mode) {
    case Mode::Directory:
        return "directory";
    case Mode::Regular:
        return "regular";
    case Mode::Executable:
        return "executable";
    case Mode::Symlink:
        return "symlink";
    default:
        unreachable();
    }
}

DirectorySink::~DirectorySink() {}

} // namespace nix::merkle
