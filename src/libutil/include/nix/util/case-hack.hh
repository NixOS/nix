#pragma once
/**
 * @file
 *
 * The "case hack": how we store file names that differ only in case on
 * a case-insensitive file system, as macOS has by default.
 *
 * In Nix's model of file system objects, `Foo` and `foo` are distinct
 * names, so a directory may contain both. When writing such a directory
 * to the host file system, all but the first get a suffix, e.g.
 * `foo~nix~case~hack~1`. When reading it back, the suffix is removed.
 *
 * This is only about how file system objects are represented on the host
 * file system, so just `RestoreSink` and `makeFSSourceAccessor` do it.
 * Everything else, such as the NAR format, only sees the real names.
 */

#include "nix/util/filename.hh"

#include <map>
#include <string>
#include <string_view>

namespace nix {

/**
 * What goes between the real name and a number.
 */
inline constexpr std::string_view caseHackSuffix = "~nix~case~hack~";

/**
 * The value of the `use-case-hack` setting.
 */
bool useCaseHackByDefault();

/**
 * Remove the case hack suffix from @p name, if it has one.
 *
 * @throws BadFilename if what is left is not a valid file name.
 */
Filename removeCaseHack(FilenameView name);

/**
 * Applies the case hack to the names of the entries of a single
 * directory, as they are created.
 */
class CaseHacker
{
    struct CaseInsensitiveCompare
    {
        bool operator()(const std::string & a, const std::string & b) const;
    };

    /**
     * The names that were left alone, and how many others collided with
     * each.
     */
    std::map<std::string, unsigned, CaseInsensitiveCompare> names;

    /**
     * The names that were not left alone, and what they became.
     */
    std::map<Filename, Filename, std::less<>> hacked;

public:
    /**
     * @return The name to use for @p name on the host file system.
     * Giving the same name again returns the same result, so that
     * creating the same entry twice is still an error.
     *
     * @throws Error if that is already the name of another entry.
     */
    Filename apply(FilenameView name);
};

} // namespace nix
