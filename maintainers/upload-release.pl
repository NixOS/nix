#! /usr/bin/env nix-shell
#! nix-shell -i perl -p awscli2 perl perlPackages.LWPUserAgent perlPackages.LWPProtocolHttps perlPackages.FileSlurp perlPackages.NetAmazonS3 perlPackages.GetoptLongDescriptive gnupg1

use strict;
use Getopt::Long::Descriptive;
use Data::Dumper;
use File::Basename;
use File::Path;
use File::Slurp;
use File::Copy;
use JSON::PP;
use LWP::UserAgent;
use Net::Amazon::S3;

delete $ENV{'shell'}; # shut up a LWP::UserAgent.pm warning

my ($opt, $usage) = describe_options(
    '%c %o <eval-id>',
    [ 'skip-docker',      'Skip Docker image upload' ],
    [ 'skip-git',         'Skip Git tagging' ],
    [ 'skip-s3',          'Skip S3 upload' ],
    [ 'docker-owner=s',   'Docker image owner', { default => 'nixos/nix' } ],
    [ 'project-root=s',   'Pristine git repository path' ],
    [ 's3-endpoint=s',    'Custom S3 endpoint' ],
    [ 's3-host=s',        'S3 host', { default => 's3-eu-west-1.amazonaws.com' } ],
    [],
    [ 'help|h',           'Show this help message', { shortcircuit => 1 } ],
    [],
    [ 'Environment variables:' ],
    [ 'AWS_ACCESS_KEY_ID' ],
    [ 'AWS_SECRET_ACCESS_KEY' ],
    [ 'AWS_SESSION_TOKEN   For OIDC' ],
    [ 'IS_LATEST           Set to "1" to mark as latest release' ],
);

print($usage->text), exit if $opt->help;

my $evalId = $ARGV[0] or do { print STDERR $usage->text; exit 1 };

die "--project-root is required unless --skip-git is specified\n" unless $opt->skip_git || $opt->project_root;

my $releasesBucketName = "nix-releases";
my $channelsBucketName = "nix-channels";

my $TMPDIR = $ENV{'TMPDIR'} // "/tmp";

my $isLatest = ($ENV{'IS_LATEST'} // "") eq "1";

# FIXME: cut&paste from nixos-channel-scripts.
sub fetch {
    my ($url, $type) = @_;

    my $ua = LWP::UserAgent->new;
    $ua->default_header('Accept', $type) if defined $type;

    my $response = $ua->get($url);
    die "could not download $url: ", $response->status_line, "\n" unless $response->is_success;

    return $response->decoded_content;
}

my $evalUrl = "https://hydra.nixos.org/eval/$evalId";
my $evalInfo = decode_json(fetch($evalUrl, 'application/json'));
#print Dumper($evalInfo);
my $flakeUrl = $evalInfo->{flake};
my $flakeInfo = decode_json(`nix flake metadata --json "$flakeUrl"` or die) if $flakeUrl;
# Flake jobsets (`maintenance-X.Y`) expose the rev via the flake URL.
# The release-artifacts jobset (`maintenance-X.Y-release`) is a legacy
# jobset whose checkout is passed in as input `src`.
my $nixRev = ($flakeInfo
              ? $flakeInfo->{revision}
              : $evalInfo->{jobsetevalinputs}->{src}->{revision}
                // $evalInfo->{jobsetevalinputs}->{nix}->{revision}) or die;

my $buildInfo = decode_json(fetch("$evalUrl/job/build.nix-everything.x86_64-linux", 'application/json'));
#print Dumper($buildInfo);

my $releaseName = $buildInfo->{nixname};
$releaseName =~ /nix-(.*)$/ or die;
my $version = $1;
$version =~ /^([0-9]+)\.([0-9]+)\.([0-9]+)$/ or die;
my $versionMajor = $1;
my $versionMajorMinor = "$1.$2";

print STDERR "Flake URL is $flakeUrl, Nix revision is $nixRev, version is $version\n";

my $releaseDir = "nix/$releaseName";

my $tmpDir = "$TMPDIR/nix-release/$releaseName";
File::Path::make_path($tmpDir);

my $narCache = "$TMPDIR/nar-cache";
File::Path::make_path($narCache);

my $binaryCache = "https://cache.nixos.org/?local-nar-cache=$narCache";

# S3 setup.
my $aws_access_key_id = $ENV{'AWS_ACCESS_KEY_ID'};
my $aws_secret_access_key = $ENV{'AWS_SECRET_ACCESS_KEY'};
my $aws_session_token = $ENV{'AWS_SESSION_TOKEN'};

my ($s3, $releasesBucket, $s3_channels, $channelsBucket);

unless ($opt->skip_s3) {
    $aws_access_key_id or die "No AWS_ACCESS_KEY_ID given.";
    $aws_secret_access_key or die "No AWS_SECRET_ACCESS_KEY given.";

    $s3 = Net::Amazon::S3->new(
        { aws_access_key_id     => $aws_access_key_id,
          aws_secret_access_key => $aws_secret_access_key,
          $aws_session_token ? (aws_session_token => $aws_session_token) : (),
          retry                 => 1,
          host                  => $opt->s3_host,
          secure                => ($opt->s3_endpoint && $opt->s3_endpoint =~ /^http:/) ? 0 : 1,
        });

    $releasesBucket = $s3->bucket($releasesBucketName) or die;

    $s3_channels = Net::Amazon::S3->new(
        { aws_access_key_id     => $aws_access_key_id,
          aws_secret_access_key => $aws_secret_access_key,
          $aws_session_token ? (aws_session_token => $aws_session_token) : (),
          retry                 => 1,
          $opt->s3_endpoint ? (host => $opt->s3_host) : (),
          $opt->s3_endpoint ? (secure => ($opt->s3_endpoint =~ /^http:/) ? 0 : 1) : (),
        });

    $channelsBucket = $s3_channels->bucket($channelsBucketName) or die;
}

sub getStorePath {
    my ($jobName, $output) = @_;
    my $buildInfo = decode_json(fetch("$evalUrl/job/$jobName", 'application/json'));
    return $buildInfo->{buildoutputs}->{$output or "out"}->{path} // die "cannot get store path for '$jobName'";
}

sub copyManual {
    my $manual;
    eval {
        $manual = getStorePath("manual");
    };
    if ($@) {
        warn "$@";
        return;
    }
    print "Manual: $manual\n";

    my $manualNar = "$tmpDir/$releaseName-manual.nar.xz";
    print "$manualNar\n";

    unless (-e $manualNar) {
        system("NIX_REMOTE=$binaryCache nix store dump-path '$manual' | xz > '$manualNar'.tmp") == 0
            or die "unable to fetch $manual\n";
        rename("$manualNar.tmp", $manualNar) or die;
    }

    unless (-e "$tmpDir/manual") {
        system("xz -d < '$manualNar' | nix-store --restore $tmpDir/manual.tmp") == 0
            or die "unable to unpack $manualNar\n";
        rename("$tmpDir/manual.tmp/share/doc/nix/manual", "$tmpDir/manual") or die;
        File::Path::remove_tree("$tmpDir/manual.tmp", {safe => 1});
    }

    my $awsEndpoint = $opt->s3_endpoint ? "--endpoint-url " . $opt->s3_endpoint : "";
    system("aws $awsEndpoint s3 sync '$tmpDir/manual' s3://$releasesBucketName/$releaseDir/manual") == 0
        or die "syncing manual to S3\n";
}

copyManual unless $opt->skip_s3;

sub downloadFile {
    my ($jobName, $productNr, $dstName) = @_;

    my $buildInfo = decode_json(fetch("$evalUrl/job/$jobName", 'application/json'));
    #print STDERR "$jobName: ", Dumper($buildInfo), "\n";

    my $srcFile = $buildInfo->{buildproducts}->{$productNr}->{path} or die "job '$jobName' lacks product $productNr\n";
    $dstName //= basename($srcFile);
    my $tmpFile = "$tmpDir/$dstName";

    if (!-e $tmpFile) {
        print STDERR "downloading $srcFile to $tmpFile...\n";

        my $fileInfo = decode_json(`NIX_REMOTE=$binaryCache nix store ls --json '$srcFile'`);

        $srcFile = $fileInfo->{target} if $fileInfo->{type} eq 'symlink';

        #print STDERR $srcFile, " ", Dumper($fileInfo), "\n";

        system("NIX_REMOTE=$binaryCache nix store cat '$srcFile' > '$tmpFile'.tmp") == 0
            or die "unable to fetch $srcFile\n";
        rename("$tmpFile.tmp", $tmpFile) or die;
    }

    my $sha256_expected = $buildInfo->{buildproducts}->{$productNr}->{sha256hash};
    my $sha256_actual = `nix hash file --base16 --type sha256 '$tmpFile'`;
    chomp $sha256_actual;
    if (defined($sha256_expected) && $sha256_expected ne $sha256_actual) {
        print STDERR "file $tmpFile is corrupt, got $sha256_actual, expected $sha256_expected\n";
        exit 1;
    }

    write_file("$tmpFile.sha256", $sha256_actual);

    return $sha256_expected;
}

# Upload docker images.
my $dockerManifest = "";
my $dockerManifestLatest = "";
my $haveDocker = 0;

unless ($opt->skip_docker) {
for my $platforms (["x86_64-linux", "amd64"], ["aarch64-linux", "arm64"]) {
    my $system = $platforms->[0];
    my $dockerPlatform = $platforms->[1];
    my $fn = "nix-$version-docker-image-$dockerPlatform.tar.gz";
    eval {
        downloadFile("dockerImage.$system", "1", $fn);
    };
    die "$@" if $@;
    $haveDocker = 1;

    print STDERR "loading docker image for $dockerPlatform...\n";
    system("docker load -i $tmpDir/$fn") == 0 or die;

    my $tag = $opt->docker_owner . ":$version-$dockerPlatform";
    my $tagMajor = $opt->docker_owner . ":$versionMajor-$dockerPlatform";
    my $tagMajorMinor = $opt->docker_owner . ":$versionMajorMinor-$dockerPlatform";
    my $latestTag = $opt->docker_owner . ":latest-$dockerPlatform";

    print STDERR "tagging $version docker image for $dockerPlatform...\n";
    system("docker tag nix:$version $tag") == 0 or die;

    # Assume non-latest is a backport release, so we still want to tag MajorMinor
    print STDERR "tagging $versionMajorMinor docker image for $dockerPlatform...\n";
    system("docker tag nix:$version $tagMajorMinor") == 0 or die;

    if ($isLatest) {
        print STDERR "tagging $versionMajor docker image for $dockerPlatform...\n";
        system("docker tag nix:$version $tagMajor") == 0 or die;

        print STDERR "tagging latest docker image for $dockerPlatform...\n";
        system("docker tag nix:$version $latestTag") == 0 or die;
    }

    print STDERR "pushing $version docker image for $dockerPlatform...\n";
    system("docker push -q $tag") == 0 or die;

    print STDERR "pushing $versionMajorMinor docker image for $dockerPlatform...\n";
    system("docker push -q $tagMajorMinor") == 0 or die;

    if ($isLatest) {
        print STDERR "pushing $versionMajor docker image for $dockerPlatform...\n";
        system("docker push -q $tagMajor") == 0 or die;

        print STDERR "pushing latest docker image for $dockerPlatform...\n";
        system("docker push -q $latestTag") == 0 or die;
    }

    $dockerManifest .= " --amend $tag";
    $dockerManifestLatest .= " --amend $latestTag"
}

if ($haveDocker) {
    my $dockerOwner = $opt->docker_owner;
    print STDERR "creating multi-platform docker manifest...\n";
    system("docker manifest rm $dockerOwner:$version");
    system("docker manifest create $dockerOwner:$version $dockerManifest") == 0 or die;
    if ($isLatest) {
        print STDERR "creating latest multi-platform docker manifest...\n";
        system("docker manifest rm $dockerOwner:latest");
        system("docker manifest create $dockerOwner:latest $dockerManifestLatest") == 0 or die;
    }

    print STDERR "pushing multi-platform docker manifest...\n";
    system("docker manifest push $dockerOwner:$version") == 0 or die;

    if ($isLatest) {
        print STDERR "pushing latest multi-platform docker manifest...\n";
        system("docker manifest push $dockerOwner:latest") == 0 or die;
    }
}
}


# Upload release files to S3.
unless ($opt->skip_s3) {
    downloadFile("binaryTarball.i686-linux", "1");
    downloadFile("binaryTarball.x86_64-linux", "1");
    downloadFile("binaryTarball.aarch64-linux", "1");
    downloadFile("binaryTarball.aarch64-darwin", "1");
    eval {
        downloadFile("binaryTarballCross.x86_64-linux.armv6l-unknown-linux-gnueabihf", "1");
    };
    warn "$@" if $@;
    eval {
        downloadFile("binaryTarballCross.x86_64-linux.armv7l-unknown-linux-gnueabihf", "1");
    };
    warn "$@" if $@;
    eval {
        downloadFile("binaryTarballCross.x86_64-linux.powerpc64-unknown-linux-gnuabielfv1", "1");
    };
    warn "$@" if $@;
    eval {
        downloadFile("binaryTarballCross.x86_64-linux.powerpc64le-unknown-linux-gnu", "1");
    };
    warn "$@" if $@;
    eval {
        downloadFile("binaryTarballCross.x86_64-linux.riscv64-unknown-linux-gnu", "1");
    };
    warn "$@" if $@;
    eval {
        downloadFile("binaryTarballCross.x86_64-linux.x86_64-unknown-freebsd", "1");
    };
    warn "$@" if $@;
    downloadFile("installerScript", "1");
    downloadFile("nixInstaller.x86_64-linux", "1", "nix-installer-x86_64-linux");
    downloadFile("nixInstaller.aarch64-linux", "1", "nix-installer-aarch64-linux");
    downloadFile("nixInstaller.aarch64-darwin", "1", "nix-installer-aarch64-darwin");
    downloadFile("nixInstallerScript", "1");
    downloadFile("buildStatic.nix-cli.x86_64-linux", "1", "nix-static-x86_64-linux");
    downloadFile("buildStatic.nix-cli.aarch64-linux", "1", "nix-static-aarch64-linux");

    # Upload nix-fallback-paths.nix.
    write_file("$tmpDir/fallback-paths.nix",
        "{\n" .
        "  x86_64-linux = \"" . getStorePath("build.nix-everything.x86_64-linux") . "\";\n" .
        "  i686-linux = \"" . getStorePath("build.nix-everything.i686-linux") . "\";\n" .
        "  aarch64-linux = \"" . getStorePath("build.nix-everything.aarch64-linux") . "\";\n" .
        "  powerpc64-linux = \"" . getStorePath("buildCross.nix-everything.powerpc64-unknown-linux-gnuabielfv1.x86_64-linux") . "\";\n" .
        "  powerpc64le-linux = \"" . getStorePath("buildCross.nix-everything.powerpc64le-unknown-linux-gnu.x86_64-linux") . "\";\n" .
        "  riscv64-linux = \"" . getStorePath("buildCross.nix-everything.riscv64-unknown-linux-gnu.x86_64-linux") . "\";\n" .
        "  aarch64-darwin = \"" . getStorePath("build.nix-everything.aarch64-darwin") . "\";\n" .
        "  x86_64-freebsd = \"" . getStorePath("buildCross.nix-everything.x86_64-unknown-freebsd.x86_64-linux") . "\";\n" .
        "}\n");

    for my $fn (glob "$tmpDir/*") {
        my $name = basename($fn);
        next if $name eq "manual";
        my $dstKey = "$releaseDir/" . $name;
        unless (defined $releasesBucket->head_key($dstKey)) {
            print STDERR "uploading $fn to s3://$releasesBucketName/$dstKey...\n";

            my $configuration = ();
            $configuration->{content_type} = "application/octet-stream";

            if ($fn =~ /.sha256|install$|nix-installer$|\.nix$/) {
                $configuration->{content_type} = "text/plain";
            }

            $releasesBucket->add_key_filename($dstKey, $fn, $configuration)
                or die $releasesBucket->err . ": " . $releasesBucket->errstr;
        }
    }

    # Update the "latest" symlink.
    $channelsBucket->add_key(
        "nix-latest/install", "",
        { "x-amz-website-redirect-location" => "https://releases.nixos.org/$releaseDir/install" })
        or die $channelsBucket->err . ": " . $channelsBucket->errstr
        if $isLatest;

    # Same for "nix-installer" symlink.
    $channelsBucket->add_key(
        "nix-latest/nix-installer", "",
        { "x-amz-website-redirect-location" => "https://releases.nixos.org/$releaseDir/nix-installer" })
        or die $channelsBucket->err . ": " . $channelsBucket->errstr
        if $isLatest;
}

# Tag the release in Git.
unless ($opt->skip_git) {
    chdir($opt->project_root) or die "Cannot chdir to " . $opt->project_root . ": $!";
    system("git remote update origin") == 0 or die;
    system("git tag --force --sign $version $nixRev -m 'Tagging release $version'") == 0 or die;
    system("git push origin refs/tags/$version") == 0 or die;
    system("git push --force-with-lease origin $nixRev:refs/heads/latest-release") == 0 or die if $isLatest;
}

File::Path::remove_tree($narCache, {safe => 1});
File::Path::remove_tree($tmpDir, {safe => 1});
