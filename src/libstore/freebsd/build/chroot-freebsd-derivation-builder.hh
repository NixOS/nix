#pragma once

#include "chroot-derivation-builder.hh"
#include "freebsd-derivation-builder.hh"

#include "nix/util/freebsd-jail.hh"

namespace nix {

struct ChrootFreeBSDDerivationBuilder : ChrootDerivationBuilder, FreeBSDDerivationBuilder
{
    std::shared_ptr<AutoRemoveJail> autoDelJail = std::make_shared<AutoRemoveJail>();

    ChrootFreeBSDDerivationBuilder(
        std::shared_ptr<BuildingStore> store,
        std::shared_ptr<DerivationBuilderCallbacks> miscMethods,
        DerivationBuilderParams params)
        : UnixDerivationBuilderImpl{store, miscMethods, params}
        , ChrootDerivationBuilder{store, miscMethods, params}
        , FreeBSDDerivationBuilder{store, miscMethods, params}
    {
    }

    virtual void cleanupBuild(bool force) override;

    void prepareSandbox() override;

    void startChild(Descriptor builderOut) override;

    freebsd::Embryo & confineEmbryo(freebsd::Embryo & embryo) override;

    void enterChroot() override;

    void addDependencyImpl(const StorePath & path) override;
};

} // namespace nix
