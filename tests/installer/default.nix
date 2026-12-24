{
  lib,
  binaryTarballs,
  binaryTarballsCross,
  nixInstallers,
  nixpkgsFor,
}:

let
  commonCheck = ''
    export NIX_CONFIG="substituters = "

    nix-env --version

    nix --extra-experimental-features nix-command store info
    nix-store --verify --check-contents
    nix store verify --all --extra-experimental-features nix-command --no-trust

    nix-channel --add file://$HOME/channel myChannel
    nix-channel --update
    [ $(nix-instantiate --eval --expr 'builtins.readFile <myChannel/someFile>') = '"someContent"' ]

    bad_mtime=$( find /nix/store/ -mindepth 1 ! -path /nix/store/.links \
                 -exec sh -c '[ "$(stat -c %Y "{}" 2>/dev/null || stat -f %m "{}")" -ne 1 ]' \; -print -quit )
    if [ -n "$bad_mtime" ]; then
      echo "bad filesystem object mtime after install:"
      stat "$bad_mtime"
      exit 1
    fi

    assert_no_nix_duplicates() {
      var_name="$1"
      eval "val=\"\$$var_name\""
      dups=$(printf '%s\n' "$val" | tr ':' '\n' | { grep -F 'nix' || true; } | sort | uniq -d)
      if [ -n "$dups" ]; then
        echo "Duplicate Nix entries in $var_name: $dups (full value: $val)" >&2
        exit 1
      fi
    }

    assert_no_nix_duplicates PATH
    assert_no_nix_duplicates XDG_DATA_DIRS

    # Nested login shell should still have nix on PATH (even when PATH is reset,
    # e.g. by Debian's /etc/profile) and should not duplicate Nix entries in
    # PATH or XDG_DATA_DIRS.
    "$SHELL" -l -c '
      set -eux
      nix-env --version
      for var_name in PATH XDG_DATA_DIRS; do
        eval "val=\"\$$var_name\""
        dups=$(printf "%s\n" "$val" | tr ":" "\n" | { grep -F "nix" || true; } | sort | uniq -d)
        if [ -n "$dups" ]; then
          echo "Duplicate Nix entries in $var_name in nested login shell: $dups (full value: $val)" >&2
          exit 1
        fi
      done
    '
    PATH="/usr/local/bin:/usr/bin:/bin" "$SHELL" -l -c '
      set -eux
      nix-env --version
    '

    # Re-sourcing the profile script must not duplicate entries or override
    # custom directory priority when Nix entries are already present.
    if [ -e /nix/var/nix/profiles/default/etc/profile.d/nix-daemon.sh ]; then
      profile_script=/nix/var/nix/profiles/default/etc/profile.d/nix-daemon.sh
    elif [ -e "$HOME/.local/state/nix/profile/etc/profile.d/nix.sh" ]; then
      profile_script="$HOME/.local/state/nix/profile/etc/profile.d/nix.sh"
    else
      profile_script="$HOME/.nix-profile/etc/profile.d/nix.sh"
    fi

    if [ -e "$HOME/.local/state/nix/profile" ]; then
      nix_link="$HOME/.local/state/nix/profile"
    else
      nix_link="$HOME/.nix-profile"
    fi

    (
      export MANPATH="/usr/share/man"
      unset __ETC_PROFILE_NIX_SOURCED
      . "$profile_script"
      unset __ETC_PROFILE_NIX_SOURCED
      . "$profile_script"
      assert_no_nix_duplicates PATH
      assert_no_nix_duplicates XDG_DATA_DIRS
      assert_no_nix_duplicates MANPATH
    )

    (
      expected_path="/custom/first:$nix_link/bin:/nix/var/nix/profiles/default/bin:/usr/bin:/bin"
      expected_xdg="/custom/first:$nix_link/share:/nix/var/nix/profiles/default/share:/usr/share"
      expected_man="/custom/first:$nix_link/share/man:/usr/share/man"
      export PATH="$expected_path"
      export XDG_DATA_DIRS="$expected_xdg"
      export MANPATH="$expected_man"
      unset __ETC_PROFILE_NIX_SOURCED
      . "$profile_script"
      [ "$PATH" = "$expected_path" ]
      [ "$XDG_DATA_DIRS" = "$expected_xdg" ]
      [ "$MANPATH" = "$expected_man" ]
    )
  '';

  installCases = rec {
    install-default = {
      install = ''
        mkdir scripted-installer
        tar --strip-components=1 -xf ./nix.tar.xz -C scripted-installer
        ./scripted-installer/install --no-channel-add
      '';
    };

    install-both-profile-links = {
      install = ''
        mkdir scripted-installer
        tar --strip-components=1 -xf ./nix.tar.xz -C scripted-installer
        ln -s $HOME/.local/state/nix/profiles/a-profile $HOME/.nix-profile
        mkdir -p $HOME/.local/state/nix
        ln -s $HOME/.local/state/nix/profiles/b-profile $HOME/.local/state/nix/profile
        ./scripted-installer/install --no-channel-add
      '';
    };

    install-force-no-daemon = {
      install = ''
        mkdir scripted-installer
        tar --strip-components=1 -xf ./nix.tar.xz -C scripted-installer
        ./scripted-installer/install --no-daemon --no-channel-add
      '';
    };

    install-force-daemon = {
      install = ''
        mkdir scripted-installer
        tar --strip-components=1 -xf ./nix.tar.xz -C scripted-installer
        ./scripted-installer/install --daemon --no-channel-add
      '';

      check = ''
        [ "$(stat -c '%a %U:%G' /nix/store 2>/dev/null || stat -f '%p %Su:%Sg' /nix/store | cut -c 2-)" = "1775 root:nixbld" ] || {
          echo "/nix/store is not 1775 root:nixbld:"
          stat /nix/store
          exit 1
        }

        # https://github.com/NixOS/nix/issues/13719 also applies to FreeBSD, so newly created store objects
        # inherit nixbld group ownership of the /nix/store directory. Get rid of this once that issue is fixed.
        bad_ownership=$( find /nix/store/ -mindepth 1 ! -path /nix/store/.links \( ! -user 0 -o \( ! -group 0 ! -group 30000 \) -o \
                         \( ! -type l \( -perm -0200 -o -perm -0020 -o -perm -0002 \) \) \) \
                         -print -quit )
        if [ -n "$bad_ownership" ]; then
          echo "bad store object ownership in the store after install:"
          stat "$bad_ownership"
          exit 1
        fi
      '';
    };

    install-force-daemon-corner-cases = {
      install = ''
        # To get some coverage on whether we preserve permissions when copying the bootstrap store.
        sudo bash -c 'echo "Defaults umask=0023" >> /etc/sudoers'
        mkdir scripted-installer
        tar --strip-components=1 -xf ./nix.tar.xz -C scripted-installer
        ./scripted-installer/install --daemon --no-channel-add
        # Test the idempotency.
        sudo mv /etc/bash.bashrc.backup-before-nix /etc/bash.bashrc || true
        sudo mv /etc/bashrc.backup-before-nix /etc/bashrc || true
        ./scripted-installer/install --daemon --no-channel-add
      '';

      check = install-force-daemon.check;
    };

    nix-installer-default = {
      install = ''
        chmod u+x ./nix-installer
        RUST_BACKTRACE="full" ./nix-installer install --no-confirm --logger pretty
      '';

      inherit (install-force-daemon) check;
    };

    nix-installer-over-scripted-daemon = {
      install = ''
        mkdir scripted-installer
        tar --strip-components=1 -xf ./nix.tar.xz -C scripted-installer
        ./scripted-installer/install --daemon --no-channel-add
        chmod u+x ./nix-installer
        RUST_BACKTRACE="full" ./nix-installer install --no-confirm --logger pretty
      '';

      inherit (install-force-daemon) check;
    };
  };

  mockChannel =
    pkgs:
    pkgs.runCommand "mock-channel" { } ''
      mkdir nixexprs
      mkdir -p $out/channel
      echo -n 'someContent' > nixexprs/someFile
      tar cvf - nixexprs | bzip2 > $out/channel/nixexprs.tar.bz2
    '';

  disableSELinux = "sudo setenforce 0";

  images = {
    # Images are named such that the DrvName logic that extracts the derivation
    # name for logs doesn't treat the everything after the `-` as the version.
    # That's accomplished by adding `v` after the dash. This makes logs more
    # legible.

    "ubuntu-v22_04" = {
      "x86_64-linux" = {
        image = import <nix/fetchurl.nix> {
          url = "https://cloud-images.ubuntu.com/releases/jammy/release-20260913/ubuntu-22.04-server-cloudimg-amd64-disk-kvm.img";
          hash = "sha256-vicNXW2BZzkUpj6DjdgPo1xXGpXEQBoOU43RWiBxVyE=";
        };
      };
    };

    "ubuntu-v24_04" = {
      "x86_64-linux" = {
        image = import <nix/fetchurl.nix> {
          url = "https://cloud-images.ubuntu.com/releases/noble/release-20260911/ubuntu-24.04-server-cloudimg-amd64.img";
          hash = "sha256-YSssDMG8QTpsuMOP1hF5TK8PK0NsUAE9izeU2xKtc1Q=";
        };
      };
    };

    "fedora-v44" = {
      "x86_64-linux" = {
        image = import <nix/fetchurl.nix> {
          url = "https://download.fedoraproject.org/pub/fedora/linux/releases/44/Cloud/x86_64/images/Fedora-Cloud-Base-Generic-44-1.7.x86_64.qcow2";
          hash = "sha256-KGgP5bNxpaguv0OjGSbghqFo5ZlJ0DlpxQk+cHH5C38=";
        };
        postBoot = disableSELinux;
      };
    };

    "rocky-v8" = {
      "x86_64-linux" = {
        image = import <nix/fetchurl.nix> {
          url = "https://dl.rockylinux.org/pub/rocky/8/images/x86_64/Rocky-8-GenericCloud-Base-8.10-20240528.0.x86_64.qcow2";
          hash = "sha256-5WBmxYYGGR6WGE3pqRg6OvM8Wby9h0DYsQygVKeonBQ=";
        };
        postBoot = disableSELinux;
      };
    };

    "rocky-v9" = {
      "x86_64-linux" = {
        image = import <nix/fetchurl.nix> {
          url = "https://dl.rockylinux.org/pub/rocky/9/images/x86_64/Rocky-9-GenericCloud-Base-9.8-20260525.0.x86_64.qcow2";
          hash = "sha256-ksIGzG95DGFYMkfu/oeJD4goQgZiwXys8kfOx4q07sg=";
        };
        postBoot = disableSELinux;
        # Needs x86_64-v2
        extraQemuOpts = "-cpu Westmere-v2";
      };
    };

    "rocky-v10" = {
      "x86_64-linux" = {
        image = import <nix/fetchurl.nix> {
          url = "https://dl.rockylinux.org/pub/rocky/10/images/x86_64/Rocky-10-GenericCloud-Base-10.2-20260525.0.x86_64.qcow2";
          hash = "sha256-n8np/xaIi7aKw5sDkuJcnJJoTVDIXxzOarVJNju8S0g=";
        };
        postBoot = disableSELinux;
        # Needs x86_64-v3
        extraQemuOpts = "-cpu Haswell-v1";
      };
    };

    # Docs on cloud-init quirks: https://gitlab.alpinelinux.org/alpine/aports/-/blob/master/community/cloud-init/README.Alpine?ref_type=heads
    "alpine-v3_23" = {
      "x86_64-linux" = {
        image = import <nix/fetchurl.nix> {
          url = "https://dl-cdn.alpinelinux.org/alpine/v3.23/releases/cloud/alpine-3.23.6-x86_64-bios-cloudinit-r0.qcow2";
          hash = "sha512-+F0E0lvjkmC273NNkY1+X2lpdf7uuuMuQtkBL6dmnWBX8gEZ0bq2fihWJIttnJaCTcaEMpT5IoSGrZ4IvBfVpg==";
        };
        shell = "/bin/sh";
        postBoot = "touch ~/.profile";
        installCases = {
          # Multi-user installer doesn't support non-bash shells or OpenRC.
          # nix-installer also doesn't work with doas.
          inherit (installCases) install-default install-both-profile-links install-force-no-daemon;
        };
      };
    };

    "freebsd-15" = {
      "x86_64-linux" = {
        crossSystem = "x86_64-unknown-freebsd";
        image = import <nix/fetchurl.nix> {
          url = "https://download.freebsd.org/releases/VM-IMAGES/15.1-RELEASE/amd64/Latest/FreeBSD-15.1-RELEASE-amd64-BASIC-CLOUDINIT-zfs.qcow2.xz";
          hash = "sha256-QVnhN9Snj0a2LTUj7dmk3Hn9DNzxfjTlMTQvUjM/QTE=";
        };
        needBash = true;
        shell = "/bin/sh";
        # https://freebsdfoundation.org/our-work/journal/browser-based-edition/freebsd-15-0/credentials-transitions-with-mdo1-and-mac_do4/
        cloudConfig = ''
          runcmd:
          - 'kldload -n mac_do'
          - 'sysctl "security.mac.do.rules=uid=\$(id -u user)>uid=0,gid=*,+gid=*"'
        '';
        installCases = {
          # Single-user installation must be modified to not use sandboxing, since it's rootful:
          # https://github.com/NixOS/nix/issues/17048. nix-installer doesn't support FreeBSD.
          inherit (installCases) install-force-daemon;
        };
      };
    };
  };

  makeTest =
    {
      imageName,
      testName,
      # The system on which the test runs.
      system,
    }:
    let
      image = images.${imageName}.${system};
      test = installCases.${testName};
      nativePkgs = nixpkgsFor.${system}.native;
      crossSystem = image.crossSystem;
      isCross = image ? crossSystem;
      crossPkgs = if isCross then nixpkgsFor.${system}.cross.${crossSystem} else nativePkgs;
      needBash = image.needBash or false;
    in
    with nixpkgsFor.${system}.native;
    runCommand "installer-test-${imageName}-${testName}"
      {
        buildInputs = [
          qemu_kvm
          openssh
          cdrkit
          colorized-logs
        ];
        image = image.image;
        postBoot = image.postBoot or "";
        installScript = test.install;
        checkScript = commonCheck + (test.check or "");
        binaryTarball =
          if isCross then binaryTarballsCross.x86_64-linux.${crossSystem} else binaryTarballs.${system};
        nixInstaller = if isCross then "" else nixInstallers.${system};
        staticBash = if needBash then crossPkgs.pkgsStatic.bash else "";
      }
      ''
        shopt -s nullglob
        set -eu

        if [[ "$image" == *.xz ]]; then
          xz -d $image -c > unpacked
          image=$PWD/unpacked
        fi

        image_type=$(qemu-img info $image | sed 's/file format: \(.*\)/\1/; t; d')
        qemu-img create -b $image -F "$image_type" -f qcow2 ./disk.qcow2
        qemu-img resize ./disk.qcow2 +2G
        ssh-keygen -t ed25519 -f ./id_test

        # Configure our test user via cloud-init to get passwordless sudo and
        # the freshly generated ssh key.
        touch meta-data
        echo "instance-id: nix-installer-test" > meta-data
        cat << EOF > user-data
        #cloud-config
        users:
        - name: user
          shell: ${image.shell or "/bin/bash"}
          sudo: ALL=(ALL) NOPASSWD:ALL
          doas:
           - permit nopass user as root
          # Workaround for alpine that refuses ssh connections with locked accounts even with keys.
          hashed_passwd: '*'
          lock_passwd: false
          ssh_authorized_keys:
          - $(cat ./id_test.pub)
          # Additional cloud-config
        ${image.cloudConfig or ""}
        EOF

        genisoimage -output seed.img -volid cidata -rational-rock -joliet user-data meta-data
        extra_qemu_opts="${image.extraQemuOpts or ""}"
        ssh_port=20022

        echo "Starting qemu..."

        qemu-kvm -m 4096 -nographic \
          -drive id=disk1,file=./disk.qcow2,if=virtio \
          -drive file=./seed.img,media=cdrom \
          -netdev user,id=net0,restrict=yes,hostfwd=tcp::$ssh_port-:22 -device virtio-net-pci,netdev=net0 \
          -run-with exit-with-parent=on \
          $extra_qemu_opts > >(ansi2txt) &

        qemu_pid=$!

        ssh_opts="-o StrictHostKeyChecking=no -i ./id_test"
        ssh="ssh -p $ssh_port -q $ssh_opts user@localhost"

        echo "Waiting for SSH..."
        for ((i = 0; i < 120; i++)); do
          echo "[ssh] Trying to connect..."
          if $ssh -- true; then
            echo "[ssh] Connected!"
            break
          fi
          if ! kill -0 $qemu_pid; then
            echo "qemu died unexpectedly"
            exit 1
          fi
          sleep 1
        done

        if [[ -n $postBoot ]]; then
          echo "Running post-boot commands..."
          $ssh "set -eux; $postBoot"
        fi

        echo "Copying installer..."
        scp -P $ssh_port $ssh_opts $binaryTarball/nix-*.tar.xz user@localhost:nix.tar.xz
        if [ -n "$staticBash" ]; then
          scp -P $ssh_port $ssh_opts $staticBash/bin/bash user@localhost:bash
        fi
        if [ -n "$nixInstaller" ]; then
          scp -P $ssh_port $ssh_opts $nixInstaller/bin/nix-installer user@localhost:nix-installer
        fi

        echo "Running installer..."
        $ssh <<EOF
          set -eux

          # TODO: The installer should probably autodetect instead of requiring manually specifying this.
          if command -v sudo; then
            export NIX_BECOME=sudo
          elif command -v doas; then
            export NIX_BECOME=doas
          elif command -v mdo; then
            export NIX_BECOME=mdo
          fi

          if [ -e "./bash" ]; then
            \$NIX_BECOME mv ./bash /bin/bash
          fi

          $installScript
        EOF

        echo "Copying the mock channel..."
        scp -r -P $ssh_port $ssh_opts ${mockChannel pkgs}/channel user@localhost:./

        echo "Testing Nix installation..."
        $ssh <<EOF
          set -eux
          $checkScript
        EOF

        echo "Done!"
        touch $out
      '';

in

builtins.mapAttrs (
  imageName: imageForSystems:
  lib.concatMapAttrs (system: image: {
    ${system} = builtins.mapAttrs (testName: test: makeTest { inherit imageName testName system; }) (
      image.installCases or installCases
    );
  }) imageForSystems
) images
