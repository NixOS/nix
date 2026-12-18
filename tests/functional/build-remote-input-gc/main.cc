#include "nix/store/build.hh"
#include "nix/store/globals.hh"
#include "nix/store/store-open.hh"

#include <iostream>

int main(int argc, char ** argv)
{
    using namespace nix;

    try {
        if (argc != 4) {
            std::cerr << "Usage: " << argv[0] << " eval-store build-store derivation\n";
            return 1;
        }

        initLibStore();

        auto evalStore = openStore(argv[1]);
        auto buildStore = openStore(argv[2]);
        auto drvPath = evalStore->parseStorePath(argv[3]);
        auto drv = evalStore->readDerivation(drvPath);

        auto basicDrv = drv.mapInputs([](const std::set<SingleDerivedPath> & inputs) {
            StorePathSet paths;

            for (auto & input : inputs) {
                auto * opaque = std::get_if<SingleDerivedPath::Opaque>(&input.raw());
                if (!opaque)
                    throw Error("test derivation has an unresolved input");

                paths.insert(opaque->path);
            }

            return paths;
        });

        auto result = buildStore->getBuilder()->buildDerivation(drvPath, basicDrv);
        if (auto * failure = result.tryGetFailure()) {
            std::cerr << failure->message() << "\n";
            return 1;
        }

        return 0;
    } catch (const std::exception & e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
