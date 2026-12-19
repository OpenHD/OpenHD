# Code signing policy

OpenHD builds Windows packages from the source revisions recorded in GitHub
Actions. A download marked **Unsigned** has no publisher signature. A
**Test-Signed** build is for internal verification only. Never install a test
certificate on a user's computer. For a signed release, check the digital
signature and timestamp in the executable's Windows file properties.

Free code signing provided by [SignPath.io](https://about.signpath.io/),
certificate by [SignPath Foundation](https://signpath.org/).

## Signing scope

The initial Foundation review covers the [Windows ground backend](https://github.com/OpenHD/OpenHD/blob/dev-release/docs/windows-ground.md).
The following table describes which binaries may be submitted from each
repository. Each project requires its own approved source and build configuration.
This list does not imply that a production certificate is already active.

| Project and build | Files submitted for signing |
| --- | --- |
| [OpenHD](https://github.com/OpenHD/OpenHD/actions/workflows/windows_ground.yml) | `openhd_ground.exe` |
| [QOpenHD](https://github.com/OpenHD/QOpenHD/actions/workflows/build_windows_installer.yml) | `QOpenHD.exe`, `QOpenHD-Uninstall.exe` and the Windows installer |
| [OpenHD ImageWriter](https://github.com/OpenHD/OpenHD-ImageWriter/actions/workflows/sign-windows.yml) | `OpenHDImageWriter.exe`, `uninstall.exe` and the Windows installer |

For the installer projects the build signs the application and uninstaller
first, verifies them and then signs the enclosing installer. Third-party DLLs,
drivers and utilities are outside the signing scope. ImageWriter's separate
filesystem resize helper is also outside this scope.

## Who can approve a release

- **Authors** are maintainers with write access to the relevant [OpenHD repositories](https://github.com/orgs/OpenHD/repositories).
- **Reviewers** are maintainers from the [OpenHD Development Team](https://github.com/orgs/OpenHD/teams/development-team),
  including [Raphael Scholle](https://github.com/raphaelscholle). Contributions
  from outside the trusted authors require review, including changes to build
  scripts, CI workflows, dependencies and packaging.
- **Release approver** for the OpenHD Windows ground backend is
  [Raphael Scholle](https://github.com/raphaelscholle). The approver must check
  the repository, revision, build results and file scope before approving each
  production signing request in SignPath. Automated test signing cannot approve a release.

Team members must use multi-factor authentication on GitHub and SignPath.
For each project the build must come from its own approved repository. Only
publish a signed release after verifying the timestamp and Windows trust chain
without adding a test certificate.

## Windows privacy policy

**OpenHD ground** stores settings and optional logs under `%APPDATA%\OpenHD`.
It receives radio traffic and forwards video and telemetry to the local computer
by default. Changing the UDP destination sends those streams to the address
you choose. Telemetry may contain location data. Use a destination you trust.
The portable ZIP installs no service or driver.

**QOpenHD** displays video, aircraft positions and telemetry. Online map requests
reveal the requested area and IP address to the selected provider. Depending
on your settings these can include [OpenStreetMap](https://osmfoundation.org/wiki/Privacy_Policy)
and [Mapbox](https://www.mapbox.com/legal/privacy). Place searches send your
query to OpenStreetMap's Nominatim service. Internet aircraft lookup sends
the search coordinates and radius to [adsb.lol](https://www.adsb.lol/docs/privacy-license).
When the map or ADS-B is enabled, QOpenHD can automatically request an
approximate location from [IPWhois](https://ipwhois.io/privacy) if aircraft
GPS and device location are unavailable. Turn off both the map and ADS-B to
disable that fallback. Avoid online place searches to keep search terms local.
Connecting a fleet account also exchanges data with the selected fleet service.
See the [QOpenHD privacy policy](https://openhdfpv.org/privacy/).

**ImageWriter** checks OpenHD's Igor service for catalogs and updates. Igor
counts downloads. It can fall back to [GitHub](https://docs.github.com/en/site-policy/privacy-policies/github-general-privacy-statement).
Download providers receive the requesting IP address and the requested file.
Optional fleet profiles and map downloads contact the selected services. The
optional Rockchip driver step downloads the vendor archive from Radxa and
checks its digest before installing the driver. Leave that option unselected
if you do not need the driver.

For questions about a specific package, contact [the OpenHD maintainers](mailto:developers@openhdfpv.org)
with the download link and build version. Do not include private keys, account
tokens or unredacted flight logs.
