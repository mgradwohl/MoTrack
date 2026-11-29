#include "library/access_policy.hpp"
#include "library/collection.hpp"
#include "library/limits.hpp"
#include "library/paths.hpp"
#include "library/resource.hpp"
#include "tracker_archive.hpp"
#include "utf8_path.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

// The access policy of the Library Browser (slice I6.1). The tables below follow docs/library-browser.md, section 4:
// `TableOfSection4` has one row per row of the design's table and one column per origin, `ConditionsInsideTheCells`
// has one case per condition a cell states ("after consent for that host", "only its own host", ...), and the
// fixture tables cover the canonical forms, the literal private-host forms and the targets of issue #301.

namespace
{

using namespace std::string_view_literals;

namespace library = motrack::library;
namespace limits = motrack::library::limits;
using library::AddressClass;
using library::Allowed;
using library::CheckedTarget;
using library::ConfirmationNeeded;
using library::ConfirmDefault;
using library::ConfirmReason;
using library::ConsentKind;
using library::ConsentNeeded;
using library::Consents;
using library::decideAccess;
using library::Decision;
using library::Origin;
using library::OriginKind;
using library::PendingTarget;
using library::PlainHttpFallback;
using library::Purpose;
using library::RefusalReason;
using library::Refused;
using library::TargetKind;
using library::TargetReference;
using library::WebScheme;

// A target can only come from the policy.
static_assert(!std::is_default_constructible_v<CheckedTarget>);
static_assert(!std::is_constructible_v<CheckedTarget, std::string>);
static_assert(!std::is_constructible_v<CheckedTarget, std::string, TargetKind, Purpose>);
static_assert(!std::is_default_constructible_v<PendingTarget>);
static_assert(!std::is_constructible_v<PendingTarget, CheckedTarget>);
static_assert(!std::is_default_constructible_v<Origin>);
static_assert(!std::is_default_constructible_v<Allowed>);
static_assert(!std::is_default_constructible_v<Decision>);

std::string_view name(RefusalReason reason)
{
    switch (reason)
    {
    case RefusalReason::TooLong:
        return "TooLong";
    case RefusalReason::InvalidText:
        return "InvalidText";
    case RefusalReason::EmptyTarget:
        return "EmptyTarget";
    case RefusalReason::UnsupportedScheme:
        return "UnsupportedScheme";
    case RefusalReason::UserInformation:
        return "UserInformation";
    case RefusalReason::MalformedUrl:
        return "MalformedUrl";
    case RefusalReason::HostNotAscii:
        return "HostNotAscii";
    case RefusalReason::DevicePath:
        return "DevicePath";
    case RefusalReason::ColonInPath:
        return "ColonInPath";
    case RefusalReason::LeftOrigin:
        return "LeftOrigin";
    case RefusalReason::LocalTargetNotBrowsed:
        return "LocalTargetNotBrowsed";
    case RefusalReason::ShareNotBrowsed:
        return "ShareNotBrowsed";
    case RefusalReason::PrivateHost:
        return "PrivateHost";
    case RefusalReason::InsecureDowngrade:
        return "InsecureDowngrade";
    case RefusalReason::RedirectNotWeb:
        return "RedirectNotWeb";
    case RefusalReason::RedirectWithoutConsent:
        return "RedirectWithoutConsent";
    case RefusalReason::TooManyRedirects:
        return "TooManyRedirects";
    }
    return "?";
}

std::string_view name(ConsentKind kind)
{
    switch (kind)
    {
    case ConsentKind::PlainHttp:
        return "PlainHttp";
    case ConsentKind::PrivateHost:
        return "PrivateHost";
    }
    return "?";
}

std::string_view name(ConfirmReason reason)
{
    switch (reason)
    {
    case ConfirmReason::LocalPathFromRemoteDocument:
        return "LocalPathFromRemoteDocument";
    case ConfirmReason::ShareFromLocalDocument:
        return "ShareFromLocalDocument";
    case ConfirmReason::ShareFromRemoteDocument:
        return "ShareFromRemoteDocument";
    }
    return "?";
}

// The verdicts a cell of the table can hold, as the text `verdict` prints.
constexpr std::string_view ALLOW = "allow";
/// "upgrade to https:; plain http: after consent for that host"
constexpr std::string_view UPGRADE = "allow the https upgrade; http after consent";
/// "... and never when the document itself came over https:"
constexpr std::string_view UPGRADE_ONLY = "allow the https upgrade; http never";
constexpr std::string_view CONSENT_PRIVATE_HOST = "consent PrivateHost";
constexpr std::string_view CONFIRM_LOCAL_PATH = "confirm LocalPathFromRemoteDocument";
constexpr std::string_view CONFIRM_SHARE = "confirm ShareFromLocalDocument";
constexpr std::string_view CONFIRM_SHARE_DEFAULT_CANCEL = "confirm ShareFromRemoteDocument, default Cancel";

std::string refuse(RefusalReason reason)
{
    return "refuse " + std::string(name(reason));
}

struct VerdictText
{
    std::string operator()(const Allowed& allowed) const
    {
        switch (allowed.plainHttp)
        {
        case PlainHttpFallback::NotApplicable:
            return std::string(ALLOW);
        case PlainHttpFallback::AfterConsent:
            return std::string(UPGRADE);
        case PlainHttpFallback::Never:
            return std::string(UPGRADE_ONLY);
        }
        return "?";
    }
    std::string operator()(const ConsentNeeded& consent) const
    {
        return "consent " + std::string(name(consent.kind));
    }
    std::string operator()(const ConfirmationNeeded& confirmation) const
    {
        return "confirm " + std::string(name(confirmation.reason)) +
               (confirmation.defaultChoice == ConfirmDefault::Cancel ? ", default Cancel" : "");
    }
    std::string operator()(const Refused& refused) const
    {
        return refuse(refused.reason);
    }
};

std::string verdict(const Decision& decision)
{
    return std::visit(VerdictText{}, decision);
}

TargetReference named(std::string_view text, std::string_view base = {})
{
    return {.text = text, .base = base};
}

/// The target of an allowed decision.
CheckedTarget allowedTarget(const Decision& decision)
{
    const auto* allowed = std::get_if<Allowed>(&decision);
    if (allowed == nullptr)
    {
        throw std::runtime_error("not allowed: " + verdict(decision));
    }
    return allowed->target;
}

/// The canonical text a decision carries: of the allowed or the pending target, or "" when there is none.
std::string targetText(const Decision& decision)
{
    if (const auto* allowed = std::get_if<Allowed>(&decision))
    {
        return allowed->target.text();
    }
    if (const auto* confirmation = std::get_if<ConfirmationNeeded>(&decision))
    {
        return confirmation->target.text();
    }
    return {};
}

Consents consentsFor(ConsentKind kind, std::string_view host)
{
    Consents consents;
    consents.grant(kind, host);
    return consents;
}

/// A user string that the policy allows, with every consent it could need: the start of a redirect chain or the
/// URL a document was fetched with.
CheckedTarget userTarget(std::string_view text)
{
    Consents consents;
    for (const auto host : {"example.org"sv, "other.example.net"sv})
    {
        consents.grant(ConsentKind::PlainHttp, host);
    }
    return allowedTarget(decideAccess(Origin::user(), named(text), Purpose::Open, consents));
}

// The table of section 4.

struct Cell
{
    std::string browse;
    std::string open;
};

Cell both(std::string_view verdictText)
{
    return {.browse = std::string(verdictText), .open = std::string(verdictText)};
}

Cell browseOpen(std::string_view browse, std::string_view open)
{
    return {.browse = std::string(browse), .open = std::string(open)};
}

struct Row
{
    std::string_view name; ///< The row's heading in the design.
    std::vector<TargetReference> targets;
    Cell user;
    Cell local;
    Cell remote;
    Cell redirect;
};

/// The four origins of the table, in the state the unconditional reading of each cell assumes: no consent has been
/// given, and the remote document and the redirecting response came over https: from a public address.
struct Columns
{
    Origin user = Origin::user();
    Origin local = Origin::localDocument();
    Origin remote = Origin::recordedRemoteDocument("https://example.org/dir/collection.xml", AddressClass::Public);
    Origin redirect = Origin::redirect(userTarget("https://example.org/start"), AddressClass::Public);
};

void expectCell(
    std::string_view column, const Origin& origin, const TargetReference& target, const Cell& cell, const Consents& consents = {})
{
    SCOPED_TRACE(std::string(column) + ": \"" + std::string(target.text) + "\" against \"" + std::string(target.base) + "\"");
    EXPECT_EQ(verdict(decideAccess(origin, target, Purpose::Browse, consents)), cell.browse) << "browse";
    EXPECT_EQ(verdict(decideAccess(origin, target, Purpose::Open, consents)), cell.open) << "open";
}

std::vector<Row> tableOfSection4()
{
    const auto leftOrigin = both(refuse(RefusalReason::LeftOrigin));
    const auto device = both(refuse(RefusalReason::DevicePath));
    const auto scheme = both(refuse(RefusalReason::UnsupportedScheme));
    const auto userInformation = both(refuse(RefusalReason::UserInformation));
    const auto notWeb = both(refuse(RefusalReason::RedirectNotWeb));
    return {
        {.name = "https:, public host",
         .targets = {named("https://example.org/dir/a.trk"),
                     named("https://other.example.org/x.trk"),
                     named("a.trk", "https://example.org/dir/"),
                     named("HTTPS://Example.ORG/a.trk"),
                     named("https://93.184.216.34/a.trk"),
                     named("https://[2001:db8::1]/a.trk"),
                     named("jar:https://example.org/a.jar!/b.html")},
         .user = both(ALLOW),      // browse, open
         .local = both(ALLOW),     // browse, open
         .remote = both(ALLOW),    // browse, open
         .redirect = both(ALLOW)}, // follow
        {.name = "http:, public host",
         .targets = {named("http://example.org/a.trk"),
                     named("http://other.example.net:8080/a.trk"),
                     named("a.trk", "http://example.org/dir/")},
         .user = both(UPGRADE),                                       // upgrade to https:; plain http: after consent for that host
         .local = both(UPGRADE),                                      // the same
         .remote = both(UPGRADE_ONLY),                                // the same, and never when the document itself came over https:
         .redirect = both(refuse(RefusalReason::InsecureDowngrade))}, // never from https:
        {.name = "Private host",
         .targets = {named("http://localhost/a.trk"),
                     named("https://localhost:8443/a.trk"),
                     named("http://127.0.0.1/a.trk"),
                     named("http://192.168.1.10/a.trk"),
                     named("https://10.0.0.5/a.trk"),
                     named("http://[::1]/a.trk"),
                     named("http://printer.local/a.trk")},
         .user = both(ALLOW),                                   // browse, open
         .local = both(CONSENT_PRIVATE_HOST),                   // consent for that host
         .remote = both(refuse(RefusalReason::PrivateHost)),    // only when the document was itself fetched from a private address
         .redirect = both(refuse(RefusalReason::PrivateHost))}, // only the redirecting host itself, under the same condition
        {.name = "Local absolute path",
         .targets = {named("C:/Users/student/x.trk"),
                     named(R"(C:\Users\student\x.trk)"),
                     named("/home/student/x.trk"),
                     named("file:///C:/Users/student/x.trk"),
                     named("file:/home/student/x.trk"),
                     named("jar:file:/C:/x.jar!/y.html"),
                     named(R"(\\?\C:\Users\student\x.trk)"),
                     named("x.trk", "C:/Users/student/Tracker Library")},
         .user = both(ALLOW),                                                                    // browse, open
         .local = both(ALLOW),                                                                   // browse, open
         .remote = browseOpen(refuse(RefusalReason::LocalTargetNotBrowsed), CONFIRM_LOCAL_PATH), // browse: never; open: confirm
         .redirect = notWeb},                                                                    // never
        // A path that is not absolute has no origin of its own ("C:x.trk" is relative to drive C's current
        // directory). A user string and a local document may name one; from the web it is a result that left its
        // origin (the row after next).
        {.name = "Local relative path",
         .targets = {named("experiments/x.trk"),
                     named("x.trk"),
                     named("x.trk", "collections"),
                     named("file:x.trk"),
                     named("&x.trk"),
                     named("C:x.trk"),
                     named("x.trk", "C:lib")},
         .user = both(ALLOW),  // browse, open
         .local = both(ALLOW), // browse, open
         .remote = leftOrigin,
         .redirect = leftOrigin},
        {.name = "UNC share, file://host/...",
         .targets = {named(R"(\\server\share\x.trk)"),
                     named("//server/share/x.trk"),
                     named("file://server/share/x.trk"),
                     named("file:////server/share/x.trk"),
                     named(R"(\\?\UNC\server\share\x.trk)"),
                     named("jar:file://server/share/a.zip!/b.html"),
                     named("x.trk", R"(\\server\share\library)")},
         .user = both(ALLOW),                                                                        // browse, open
         .local = browseOpen(refuse(RefusalReason::ShareNotBrowsed), CONFIRM_SHARE),                 // browse: never; open: confirm
         .remote = browseOpen(refuse(RefusalReason::ShareNotBrowsed), CONFIRM_SHARE_DEFAULT_CANCEL), // ...; open: confirm, default Cancel
         .redirect = notWeb},                                                                        // never
        {.name = "A result that left its origin without a new one (../ past the host)",
         .targets = {named("../../../../Windows/win.ini", "https://example.org/dir/"),
                     named("../../a.trk", "https://example.org/dir"),
                     named("../../../a.trk", "https://example.org/dir"),
                     named("../../../x.trk", "C:/lib"),
                     named(R"(..\..\..\x.trk)", R"(C:\lib)")},
         .user = leftOrigin, // not applicable: a user string has no base; one that is given a base is refused
         .local = leftOrigin,
         .remote = leftOrigin,
         .redirect = leftOrigin}, // never
        {.name = "Device paths, reserved device names",
         .targets = {named(R"(\\.\PhysicalDrive0)"),
                     named(R"(\\.\C:\x.trk)"),
                     named("//./pipe/x"),
                     named(R"(\\?\GLOBALROOT\Device\HarddiskVolume1\x.trk)"),
                     named(R"(\\?\Volume{b75e2c83-0000-0000-0000-602f00000000}\x.trk)"),
                     named(R"(\??\C:\x.trk)"),
                     named("NUL"),
                     named(R"(C:\dir\CON)"),
                     named("C:/dir/com1.txt"),
                     named("aux.trk"),
                     named(R"(\\server\share\LPT1)"),
                     named("file:///C:/dir/NUL"),
                     named("prn", "C:/lib")},
         .user = device,
         .local = device,
         .remote = device,
         .redirect = device}, // never
        {.name = "Any other scheme",
         .targets = {named("ftp://example.org/a.trk"),
                     named("smb://server/share/a.trk"),
                     named("qrc:/a.html"),
                     named("data:text/html,<p>x</p>"),
                     named("mailto:someone@example.org"),
                     named("javascript:alert(1)"),
                     named("x-custom://thing"),
                     named("about:blank"),
                     named("ws://example.org/"),
                     named("jar:jar:file:/C:/x.jar!/y.jar!/z.html")},
         .user = scheme,
         .local = scheme,
         .remote = scheme,
         .redirect = scheme}, // never
        {.name = "A URL with user information",
         .targets = {named("https://user:password@example.org/a.trk"),
                     named("http://user@example.org/a.trk"),
                     named("https://user:password@localhost/a.trk"),
                     named("HTTPS://USER@EXAMPLE.ORG/"),
                     named("https://@example.org/"),
                     named("file://user@server/share/x.trk"),
                     named("jar:https://user@example.org/a.jar!/b.html")},
         .user = userInformation, // refuse, asking to remove it
         .local = userInformation,
         .remote = userInformation,
         .redirect = userInformation}, // never
    };
}

TEST(LibraryAccessPolicy, TableOfSection4)
{
    const Columns columns;
    for (const auto& row : tableOfSection4())
    {
        SCOPED_TRACE(row.name);
        for (const auto& target : row.targets)
        {
            expectCell("user", columns.user, target, row.user);
            expectCell("local document", columns.local, target, row.local);
            expectCell("remote document", columns.remote, target, row.remote);
            expectCell("redirect", columns.redirect, target, row.redirect);
        }
    }
}

/// One condition that a cell of the table states.
struct Condition
{
    std::string_view cell;
    Origin origin;
    Consents consents;
    TargetReference target;
    std::string expected;       ///< For browse and open alike.
    std::string_view text = {}; ///< The canonical target when it is allowed.
};

TEST(LibraryAccessPolicy, ConditionsInsideTheCells)
{
    const auto user = Origin::user();
    const auto local = Origin::localDocument();
    const auto overHttps = Origin::recordedRemoteDocument("https://example.org/dir/c.xml", AddressClass::Public);
    const auto overHttp = Origin::recordedRemoteDocument("http://example.org/dir/c.xml", AddressClass::Public);
    const auto fromHttps = Origin::redirect(userTarget("https://example.org/start"), AddressClass::Public);
    const auto fromHttp = Origin::redirect(userTarget("http://example.org/start"), AddressClass::Public);
    // Content that itself came from a private address.
    const auto privateDocument = Origin::recordedRemoteDocument("http://192.168.1.10/lib/c.xml", AddressClass::Private);
    const auto privateOverHttps = Origin::recordedRemoteDocument("https://192.168.1.10/lib/c.xml", AddressClass::Private);
    const auto privateRedirect = Origin::redirect(userTarget("http://192.168.1.10/start"), AddressClass::Private);
    // A host that is private by its name but answered from a public address, and the reverse.
    const auto privateNamePublicAddress = Origin::recordedRemoteDocument("http://printer.local/c.xml", AddressClass::Public);
    const auto publicNamePrivateAddress = Origin::recordedRemoteDocument("http://intranet.example/c.xml", AddressClass::Private);
    const auto privateNameRedirect = Origin::redirect(userTarget("http://printer.local/start"), AddressClass::Public);

    const auto plainHttp = consentsFor(ConsentKind::PlainHttp, "example.org");
    const auto privateHost = consentsFor(ConsentKind::PrivateHost, "localhost");
    const auto downgrade = refuse(RefusalReason::InsecureDowngrade);
    const auto notOwnHost = refuse(RefusalReason::PrivateHost);
    const std::string allow(ALLOW);
    const std::string upgrade(UPGRADE);

    const std::vector<Condition> conditions = {
        // http:, public host.
        {.cell = "http / user: plain http after consent for that host",
         .origin = user,
         .consents = plainHttp,
         .target = named("http://example.org/a.trk"),
         .expected = allow,
         .text = "http://example.org/a.trk"},
        {.cell = "http / user: without consent the target is the https upgrade",
         .origin = user,
         .consents = {},
         .target = named("http://example.org:8080/a.trk?x=1"),
         .expected = upgrade,
         .text = "https://example.org:8080/a.trk?x=1"},
        {.cell = "http / user: consent is for that host only",
         .origin = user,
         .consents = plainHttp,
         .target = named("http://www.example.org/a.trk"),
         .expected = upgrade,
         .text = "https://www.example.org/a.trk"},
        {.cell = "http / user: consent to reach a private host is another question",
         .origin = user,
         .consents = consentsFor(ConsentKind::PrivateHost, "example.org"),
         .target = named("http://example.org/a.trk"),
         .expected = upgrade,
         .text = "https://example.org/a.trk"},
        {.cell = "http / local document: the same",
         .origin = local,
         .consents = plainHttp,
         .target = named("a.trk", "http://example.org/dir/"),
         .expected = allow,
         .text = "http://example.org/dir/a.trk"},
        {.cell = "http / remote document over http: the same, without consent",
         .origin = overHttp,
         .consents = {},
         .target = named("http://example.org/a.trk"),
         .expected = upgrade,
         .text = "https://example.org/a.trk"},
        {.cell = "http / remote document over http: the same, after consent",
         .origin = overHttp,
         .consents = plainHttp,
         .target = named("http://example.org/a.trk"),
         .expected = allow,
         .text = "http://example.org/a.trk"},
        {.cell = "http / remote document: never when the document itself came over https, consent or not",
         .origin = overHttps,
         .consents = plainHttp,
         .target = named("http://example.org/a.trk"),
         .expected = std::string(UPGRADE_ONLY),
         .text = "https://example.org/a.trk"},
        {.cell = "http / redirect: never from https, consent or not",
         .origin = fromHttps,
         .consents = plainHttp,
         .target = named("http://example.org/b.trk"),
         .expected = downgrade},
        {.cell = "http / redirect: from http only to a host with consent",
         .origin = fromHttp,
         .consents = plainHttp,
         .target = named("http://example.org/b.trk"),
         .expected = allow,
         .text = "http://example.org/b.trk"},
        {.cell = "http / redirect: from http to a host without consent",
         .origin = fromHttp,
         .consents = plainHttp,
         .target = named("http://other.example.net/b.trk"),
         .expected = refuse(RefusalReason::RedirectWithoutConsent)},
        {.cell = "https / redirect: follow, also from http",
         .origin = fromHttp,
         .consents = {},
         .target = named("https://other.example.net/b.trk"),
         .expected = allow,
         .text = "https://other.example.net/b.trk"},
        // Private host.
        {.cell = "private / user: as written, plain http included",
         .origin = user,
         .consents = {},
         .target = named("http://localhost:8080/a.trk"),
         .expected = allow,
         .text = "http://localhost:8080/a.trk"},
        {.cell = "private / local document: after consent for that host",
         .origin = local,
         .consents = privateHost,
         .target = named("http://localhost/a.trk"),
         .expected = allow,
         .text = "http://localhost/a.trk"},
        {.cell = "private / local document: consent is for that host only",
         .origin = local,
         .consents = privateHost,
         .target = named("http://127.0.0.1/a.trk"),
         .expected = std::string(CONSENT_PRIVATE_HOST)},
        {.cell = "private / local document: consent to plain http is another question",
         .origin = local,
         .consents = consentsFor(ConsentKind::PlainHttp, "localhost"),
         .target = named("http://localhost/a.trk"),
         .expected = std::string(CONSENT_PRIVATE_HOST)},
        {.cell = "private / remote document: fetched from a private address, its own host",
         .origin = privateDocument,
         .consents = {},
         .target = named("a.trk", "http://192.168.1.10/lib/"),
         .expected = allow,
         .text = "http://192.168.1.10/lib/a.trk"},
        {.cell = "private / remote document: its own host in another spelling and on another port",
         .origin = privateDocument,
         .consents = {},
         .target = named("http://0xC0A8010A:8080/a.trk"),
         .expected = allow,
         .text = "http://192.168.1.10:8080/a.trk"},
        {.cell = "private / remote document: and then only its own host",
         .origin = privateDocument,
         .consents = {},
         .target = named("http://192.168.1.11/a.trk"),
         .expected = notOwnHost},
        {.cell = "private / remote document: not the loopback of the user's machine either",
         .origin = privateDocument,
         .consents = consentsFor(ConsentKind::PrivateHost, "localhost"),
         .target = named("http://localhost/a.trk"),
         .expected = notOwnHost},
        {.cell = "private / remote document: decided by the address it was fetched from, not by its name",
         .origin = privateNamePublicAddress,
         .consents = {},
         .target = named("http://printer.local/a.trk"),
         .expected = notOwnHost},
        {.cell = "private / remote document: a public name fetched from a private address reaches no other private host",
         .origin = publicNamePrivateAddress,
         .consents = {},
         .target = named("http://10.0.0.5/a.trk"),
         .expected = notOwnHost},
        {.cell = "private / remote document: no downgrade on its own host",
         .origin = privateOverHttps,
         .consents = {},
         .target = named("http://192.168.1.10/a.trk"),
         .expected = downgrade},
        {.cell = "private / remote document: https on its own host",
         .origin = privateOverHttps,
         .consents = {},
         .target = named("https://192.168.1.10/a.trk"),
         .expected = allow,
         .text = "https://192.168.1.10/a.trk"},
        {.cell = "private / redirect: only the redirecting host itself",
         .origin = privateRedirect,
         .consents = {},
         .target = named("http://192.168.1.10/b.trk"),
         .expected = allow,
         .text = "http://192.168.1.10/b.trk"},
        {.cell = "private / redirect: another private host",
         .origin = privateRedirect,
         .consents = {},
         .target = named("http://192.168.1.11/b.trk"),
         .expected = notOwnHost},
        {.cell = "private / redirect: under the same condition (a private address)",
         .origin = privateNameRedirect,
         .consents = {},
         .target = named("http://printer.local/b.trk"),
         .expected = notOwnHost},
        {.cell = "private / redirect: from a public host",
         .origin = fromHttps,
         .consents = consentsFor(ConsentKind::PrivateHost, "127.0.0.1"),
         .target = named("https://127.0.0.1/b.trk"),
         .expected = notOwnHost},
    };
    for (const auto& condition : conditions)
    {
        SCOPED_TRACE(condition.cell);
        expectCell("", condition.origin, condition.target, both(condition.expected), condition.consents);
        EXPECT_EQ(targetText(decideAccess(condition.origin, condition.target, Purpose::Open, condition.consents)), condition.text);
    }
}

TEST(LibraryAccessPolicy, AnEntryWithoutARecordGetsTheStrictestOrigin)
{
    const auto unrecorded = Origin::unrecordedRemoteDocument();
    EXPECT_EQ(unrecorded.kind(), OriginKind::RemoteDocument);
    EXPECT_EQ(unrecorded.host(), "");
    EXPECT_EQ(unrecorded.scheme(), WebScheme::Https);
    EXPECT_EQ(unrecorded.fetchedFrom(), AddressClass::Public);
    // A record the policy cannot read, and a document that was not fetched from the web, are no record.
    for (const auto* url :
         {"", "not a url", "file:///C:/x.xml", "ftp://example.org/c.xml", "https://user@example.org/c.xml", "https:/c.xml"})
    {
        EXPECT_EQ(Origin::recordedRemoteDocument(url, AddressClass::Private), unrecorded) << url;
    }
    const std::string tooLong = "https://example.org/" + std::string(limits::MAX_TARGET_BYTES, 'a');
    EXPECT_EQ(Origin::recordedRemoteDocument(tooLong, AddressClass::Private), unrecorded);
    EXPECT_EQ(Origin::remoteDocument(userTarget("C:/lib/c.xml"), AddressClass::Private), unrecorded);

    Consents everything;
    for (const auto* host : {"example.org", "localhost", "127.0.0.1", ""})
    {
        everything.grant(ConsentKind::PlainHttp, host);
        everything.grant(ConsentKind::PrivateHost, host);
    }
    const auto privateHost = both(refuse(RefusalReason::PrivateHost));
    expectCell("unrecorded", unrecorded, named("https://example.org/a.trk"), both(ALLOW), everything);
    expectCell("unrecorded", unrecorded, named("http://example.org/a.trk"), both(UPGRADE_ONLY), everything);
    expectCell("unrecorded", unrecorded, named("http://localhost/a.trk"), privateHost, everything);
    expectCell("unrecorded", unrecorded, named("https://127.0.0.1/a.trk"), privateHost, everything);
    expectCell("unrecorded", unrecorded, named("C:/x.trk"), browseOpen(refuse(RefusalReason::LocalTargetNotBrowsed), CONFIRM_LOCAL_PATH));
}

TEST(LibraryAccessPolicy, OriginsRecordTheNamingDocument)
{
    EXPECT_EQ(Origin::user().kind(), OriginKind::User);
    EXPECT_EQ(Origin::user().scheme(), std::nullopt);
    EXPECT_EQ(Origin::user().fetchedFrom(), std::nullopt);
    EXPECT_EQ(Origin::localDocument().kind(), OriginKind::LocalDocument);
    EXPECT_EQ(Origin::localDocument().host(), "");

    const auto recorded = Origin::recordedRemoteDocument("HTTP://Example.ORG:8080/Dir/c.xml#top", AddressClass::Private);
    EXPECT_EQ(recorded.kind(), OriginKind::RemoteDocument);
    EXPECT_EQ(recorded.scheme(), WebScheme::Http);
    EXPECT_EQ(recorded.host(), "example.org");
    EXPECT_EQ(recorded.fetchedFrom(), AddressClass::Private);
    EXPECT_EQ(recorded.redirectsFollowed(), 0U);
    EXPECT_EQ(Origin::recordedRemoteDocument("https://0x7f.1/c.xml", AddressClass::Private).host(), "127.0.0.1");

    const auto fetched = userTarget("https://example.org/dir/c.xml");
    EXPECT_EQ(Origin::remoteDocument(fetched, AddressClass::Public), Origin::recordedRemoteDocument(fetched.text(), AddressClass::Public));
    const auto redirect = Origin::redirect(fetched, AddressClass::Public);
    EXPECT_EQ(redirect.kind(), OriginKind::Redirect);
    EXPECT_EQ(redirect.host(), "example.org");
    EXPECT_EQ(redirect.scheme(), WebScheme::Https);
}

TEST(LibraryAccessPolicy, ConsentsArePerKindAndHost)
{
    Consents consents;
    EXPECT_FALSE(consents.has(ConsentKind::PlainHttp, "example.org"));
    consents.grant(ConsentKind::PlainHttp, "example.org");
    consents.grant(ConsentKind::PlainHttp, "example.org");
    EXPECT_TRUE(consents.has(ConsentKind::PlainHttp, "example.org"));
    EXPECT_FALSE(consents.has(ConsentKind::PrivateHost, "example.org"));
    EXPECT_FALSE(consents.has(ConsentKind::PlainHttp, "www.example.org"));
    EXPECT_FALSE(consents.has(ConsentKind::PlainHttp, "EXAMPLE.ORG")) << "hosts are compared as the policy spells them";
    consents.revoke(ConsentKind::PrivateHost, "example.org");
    EXPECT_TRUE(consents.has(ConsentKind::PlainHttp, "example.org"));
    consents.revoke(ConsentKind::PlainHttp, "example.org");
    EXPECT_FALSE(consents.has(ConsentKind::PlainHttp, "example.org"));

    // The request names the kind and the host in the policy's spelling; granting it is enough.
    const auto decision = decideAccess(Origin::localDocument(), named("HTTP://LocalHost.:8080/a.trk"), Purpose::Browse, consents);
    const auto* needed = std::get_if<ConsentNeeded>(&decision);
    ASSERT_NE(needed, nullptr) << verdict(decision);
    EXPECT_EQ(needed->kind, ConsentKind::PrivateHost);
    EXPECT_EQ(needed->host, "localhost.");
    consents.grant(needed->kind, needed->host);
    EXPECT_EQ(verdict(decideAccess(Origin::localDocument(), named("HTTP://LocalHost.:8080/a.trk"), Purpose::Browse, consents)), ALLOW);
    // After a failed https upgrade the consent is for the target's host.
    const auto upgraded = decideAccess(Origin::user(), named("http://Example.org/a.trk"), Purpose::Open, consents);
    ASSERT_EQ(verdict(upgraded), UPGRADE);
    consents.grant(ConsentKind::PlainHttp, allowedTarget(upgraded).host());
    EXPECT_EQ(targetText(decideAccess(Origin::user(), named("http://Example.org/a.trk"), Purpose::Open, consents)),
              "http://example.org/a.trk");
}

TEST(LibraryAccessPolicy, CheckedTargetsDescribeWhatWasChecked)
{
    const auto web = allowedTarget(decideAccess(Origin::user(), named("HTTPS://Example.org:8443/a.trk"), Purpose::Browse, {}));
    EXPECT_EQ(web.text(), "https://example.org:8443/a.trk");
    EXPECT_EQ(web.kind(), TargetKind::Web);
    EXPECT_EQ(web.purpose(), Purpose::Browse);
    EXPECT_EQ(web.scheme(), WebScheme::Https);
    EXPECT_EQ(web.host(), "example.org");
    EXPECT_EQ(web.literalHostClass(), AddressClass::Public);
    EXPECT_EQ(web.redirectsFollowed(), 0U);
    EXPECT_EQ(userTarget("http://[FE80::1%25eth0]:8080/").literalHostClass(), AddressClass::Private);

    const auto path = allowedTarget(decideAccess(Origin::user(), named(R"(C:\lib\a.trk)"), Purpose::Open, {}));
    EXPECT_EQ(path.text(), "C:/lib/a.trk");
    EXPECT_EQ(path.kind(), TargetKind::LocalPath);
    EXPECT_EQ(path.purpose(), Purpose::Open);
    EXPECT_EQ(path.scheme(), std::nullopt);
    EXPECT_EQ(path.host(), "");
    EXPECT_EQ(path.literalHostClass(), std::nullopt);
    EXPECT_EQ(userTarget(R"(\\server\share\a.trk)").kind(), TargetKind::NetworkShare);

    // A confirmation shows the resolved path and gives the target only through the user's answer.
    const auto remote = Origin::recordedRemoteDocument("https://example.org/c.xml", AddressClass::Public);
    const auto decision = decideAccess(remote, named("file:///C:/Users/student/x%20y.trk"), Purpose::Open, {});
    const auto* confirmation = std::get_if<ConfirmationNeeded>(&decision);
    ASSERT_NE(confirmation, nullptr) << verdict(decision);
    EXPECT_EQ(confirmation->reason, ConfirmReason::LocalPathFromRemoteDocument);
    EXPECT_EQ(confirmation->defaultChoice, ConfirmDefault::Unspecified);
    EXPECT_EQ(confirmation->target.text(), "C:/Users/student/x y.trk");
    EXPECT_EQ(confirmation->target.kind(), TargetKind::LocalPath);
    const auto confirmed = confirmation->target.confirmedByUser();
    EXPECT_EQ(confirmed.text(), "C:/Users/student/x y.trk");
    EXPECT_EQ(confirmed.purpose(), Purpose::Open);
    EXPECT_EQ(confirmed, userTarget("C:/Users/student/x y.trk"));
}

// Canonical forms.

struct CanonicalCase
{
    TargetReference target;
    TargetKind kind = TargetKind::Web;
    std::string_view text;
};

TEST(LibraryAccessPolicy, CanonicalForms)
{
    const auto web = TargetKind::Web;
    const auto path = TargetKind::LocalPath;
    const auto share = TargetKind::NetworkShare;
    const std::vector<CanonicalCase> cases = {
        // http(s): lower-case scheme and host, default port and fragment dropped, wire-ready path and query.
        {.target = named("HTTPS://Example.ORG/Dir/A.trk"), .kind = web, .text = "https://example.org/Dir/A.trk"},
        {.target = named("hTtPs://example.org"), .kind = web, .text = "https://example.org/"},
        {.target = named("https://example.org?x=1"), .kind = web, .text = "https://example.org/?x=1"},
        {.target = named("https://example.org:443/a"), .kind = web, .text = "https://example.org/a"},
        {.target = named("https://example.org:/a"), .kind = web, .text = "https://example.org/a"},
        {.target = named("https://example.org:8443/a"), .kind = web, .text = "https://example.org:8443/a"},
        {.target = named("https://example.org:80/a"), .kind = web, .text = "https://example.org:80/a"},
        {.target = named("HTTP://LOCALHOST:80/a"), .kind = web, .text = "http://localhost/a"},
        {.target = named("http://localhost:443/a"), .kind = web, .text = "http://localhost:443/a"},
        {.target = named("https://example.org/a#fragment"), .kind = web, .text = "https://example.org/a"},
        {.target = named("https://example.org#fragment"), .kind = web, .text = "https://example.org/"},
        {.target = named("https://EXAMPLE.org./a"), .kind = web, .text = "https://example.org./a"},
        {.target = named("https://xn--bcher-kva.example/a"), .kind = web, .text = "https://xn--bcher-kva.example/a"},
        {.target = named("https://my_host-1.example/a"), .kind = web, .text = "https://my_host-1.example/a"},
        {.target = named("https://example.org/a b/\xC3\xA9.trk"), .kind = web, .text = "https://example.org/a%20b/%C3%A9.trk"},
        {.target = named("https://example.org/x?q=\"<>[]^`{|}"),
         .kind = web,
         .text = "https://example.org/x?q=%22%3C%3E%5B%5D%5E%60%7B%7C%7D"},
        {.target = named("https://example.org/a%20b"), .kind = web, .text = "https://example.org/a%20b"},
        {.target = named("https://example.org/%7e%2F%2e%2e%2f"), .kind = web, .text = "https://example.org/%7e%2F%2e%2e%2f"},
        {.target = named("https://example.org/a%2520b"), .kind = web, .text = "https://example.org/a%2520b"},
        {.target = named("https://example.org/a%00b"), .kind = web, .text = "https://example.org/a%00b"},
        {.target = named("https://example.org/a/../b/./c"), .kind = web, .text = "https://example.org/a/../b/./c"},
        {.target = named(R"(https:\\example.org\dir\a.trk)"), .kind = web, .text = "https://example.org/dir/a.trk"},
        {.target = named(R"(https://example.org\@evil.example/x)"), .kind = web, .text = "https://example.org/@evil.example/x"},
        {.target = named("https://example.org/a@b:c"), .kind = web, .text = "https://example.org/a@b:c"},
        {.target = named("https://www.compadre.org/osp/services/REST/osp_tracker.cfm?verb=Identify&OSPType=Tracker&OSPSubject=223"),
         .kind = web,
         .text = "https://www.compadre.org/osp/services/REST/osp_tracker.cfm?verb=Identify&OSPType=Tracker&OSPSubject=223"},
        {.target = named("../videos/a b.mp4", "https://example.org/dir/sub"),
         .kind = web,
         .text = "https://example.org/dir/videos/a%20b.mp4"},
        {.target = named("pendulum.trz!/html/info.html", "https://example.org/exp/"),
         .kind = web,
         .text = "https://example.org/exp/pendulum.trz!/html/info.html"},
        {.target = named("JAR:https://example.org/a.jar!/b.html"), .kind = web, .text = "https://example.org/a.jar!/b.html"},
        // A plain "%5C" is never a backslash: it stays what the collection wrote, on the collection's host.
        {.target = named("%5C%5Chost%5Cshare", "https://example.org/dir/"),
         .kind = web,
         .text = "https://example.org/dir/%5C%5Chost%5Cshare"},
        // Local paths: backslashes become slashes; nothing else changes.
        {.target = named(R"(C:\Users\Student\Tracker Library\a.trk)"), .kind = path, .text = "C:/Users/Student/Tracker Library/a.trk"},
        {.target = named(R"(C:\dir/sub\x.trk)"), .kind = path, .text = "C:/dir/sub/x.trk"},
        {.target = named("/home/u/a b.trk"), .kind = path, .text = "/home/u/a b.trk"},
        {.target = named("/home/u/chute libre \xC3\xA9.trk"), .kind = path, .text = "/home/u/chute libre \xC3\xA9.trk"},
        {.target = named("C:x.trk"), .kind = path, .text = "C:x.trk"},
        {.target = named("c:/x.trk"), .kind = path, .text = "c:/x.trk"},
        {.target = named("C:/a/../b/./x.trk"), .kind = path, .text = "C:/a/../b/./x.trk"},
        {.target = named("C:/a#b?c.trk"), .kind = path, .text = "C:/a#b?c.trk"},
        {.target = named(R"(..\Exp\a.trk)", R"(C:\Users\Student\Tracker Library)"), .kind = path, .text = "C:/Users/Student/Exp/a.trk"},
        {.target = named("a.trz!/html/info.html", "C:/lib"), .kind = path, .text = "C:/lib/a.trz!/html/info.html"},
        // Short (8.3) names, trailing dots and trailing spaces are kept: the string is used as it is.
        {.target = named("C:/PROGRA~1/Tracker/EXPERI~1.TRK"), .kind = path, .text = "C:/PROGRA~1/Tracker/EXPERI~1.TRK"},
        {.target = named("C:/dir./file.trk."), .kind = path, .text = "C:/dir./file.trk."},
        {.target = named("C:/dir /file.trk "), .kind = path, .text = "C:/dir /file.trk "},
        {.target = named(" dir/x.trk "), .kind = path, .text = " dir/x.trk "},
        // In a plain path "%5C%5C" is four characters of a file name, also below a local base.
        {.target = named("C:/lib/%5C%5Chost%5Cshare"), .kind = path, .text = "C:/lib/%5C%5Chost%5Cshare"},
        {.target = named("%5C%5Chost%5Cshare", "C:/lib"), .kind = path, .text = "C:/lib/%5C%5Chost%5Cshare"},
        {.target = named("%5C%5Chost%5Cshare"), .kind = path, .text = "%5C%5Chost%5Cshare"},
        // file: is decoded once into the path it names.
        {.target = named("file:/C:/Users/student/x.trk"), .kind = path, .text = "C:/Users/student/x.trk"},
        {.target = named("file:///C:/Users/student/x.trk"), .kind = path, .text = "C:/Users/student/x.trk"},
        {.target = named("file:C:/Users/student/x.trk"), .kind = path, .text = "C:/Users/student/x.trk"},
        {.target = named("FILE:///C:/Users/student/x.trk"), .kind = path, .text = "C:/Users/student/x.trk"},
        {.target = named("file:///C%3A/Users/student/x.trk"), .kind = path, .text = "C:/Users/student/x.trk"},
        {.target = named("file:///C:%5CUsers%5Cstudent%5Cx.trk"), .kind = path, .text = "C:/Users/student/x.trk"},
        {.target = named(R"(file:\\\C:\Users\student\x.trk)"), .kind = path, .text = "C:/Users/student/x.trk"},
        {.target = named("file:///C:"), .kind = path, .text = "C:"},
        {.target = named("file:///C:/a%20b/%C3%A9.trk"), .kind = path, .text = "C:/a b/\xC3\xA9.trk"},
        {.target = named("file:///home/u/x.trk#fragment"), .kind = path, .text = "/home/u/x.trk"},
        {.target = named("file:///home/u/a%23b.trk"), .kind = path, .text = "/home/u/a#b.trk"},
        {.target = named("file:/home/u/x.trk"), .kind = path, .text = "/home/u/x.trk"},
        {.target = named("file:x.trk"), .kind = path, .text = "x.trk"},
        {.target = named("a.trk", "file:/C:/lib/"), .kind = path, .text = "C:/lib/a.trk"},
        // Double encoding: "%255C" is decoded to the characters "%5C" and no further.
        {.target = named("file:///C:/a%2520b.trk"), .kind = path, .text = "C:/a%20b.trk"},
        {.target = named("file:///%255C%255Chost%255Cshare/x.trk"), .kind = path, .text = "/%5C%5Chost%5Cshare/x.trk"},
        // jar: is unwrapped to its archive path.
        {.target = named("jar:file:/C:/x.jar!/y.html"), .kind = path, .text = "C:/x.jar!/y.html"},
        {.target = named("Jar:File:///C:/a%20b.zip!/y.html"), .kind = path, .text = "C:/a b.zip!/y.html"},
        {.target = named("jar:x.jar!/y.html"), .kind = path, .text = "x.jar!/y.html"},
        // One Windows prefix is removed.
        {.target = named(R"(\\?\C:\Users\x.trk)"), .kind = path, .text = "C:/Users/x.trk"},
        {.target = named("//?/C:/Users/x.trk"), .kind = path, .text = "C:/Users/x.trk"},
        {.target = named(R"(\\?\C:)"), .kind = path, .text = "C:"},
        {.target = named("a.trk", R"(\\?\C:\lib)"), .kind = path, .text = "C:/lib/a.trk"},
        {.target = named("file:%5C%5C%3F%5CC:%5Cx.trk"), .kind = path, .text = "C:/x.trk"},
        // Shares, in every spelling.
        {.target = named(R"(\\server\share\x.trk)"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named("//server/share/x.trk"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named(R"(\/server/share\x.trk)"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named(R"(/\server\share/x.trk)"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named("file://server/share/x.trk"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named("file:////server/share/x.trk"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named(R"(file:\\server\share\x.trk)"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named("file:%5C%5Cserver%5Cshare%5Cx.trk"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named("file:%2F%2Fserver%2Fshare%2Fx.trk"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named(R"(\\?\UNC\server\share\x.trk)"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named("//?/unc/server/share/x.trk"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named("file://server/share/a%20b.trk"), .kind = share, .text = "//server/share/a b.trk"},
        {.target = named("file://server"), .kind = share, .text = "//server"},
        {.target = named("//server"), .kind = share, .text = "//server"},
        {.target = named("x.trk", "//server/share"), .kind = share, .text = "//server/share/x.trk"},
        {.target = named("jar:file://server/share/a.zip!/b.html"), .kind = share, .text = "//server/share/a.zip!/b.html"},
        // A host in a file: URL is a share, also when it is called localhost.
        {.target = named("file://localhost/home/u/x.trk"), .kind = share, .text = "//localhost/home/u/x.trk"},
        // Extra slashes do not make a share a local path.
        {.target = named("file://///server/share/x.trk"), .kind = share, .text = "///server/share/x.trk"},
        {.target = named("file:/%5C%5Cserver%5Cshare/x.trk"), .kind = share, .text = "///server/share/x.trk"},
        {.target = named("file:///%2F%2Fserver/share/x.trk"), .kind = share, .text = "///server/share/x.trk"},
        {.target = named("///server/share/x.trk"), .kind = share, .text = "///server/share/x.trk"},
    };
    for (const auto& item : cases)
    {
        SCOPED_TRACE(std::string(item.target.text) + " against \"" + std::string(item.target.base) + "\"");
        const auto decision = decideAccess(Origin::user(), item.target, Purpose::Open, {});
        ASSERT_EQ(verdict(decision), ALLOW);
        const auto target = allowedTarget(decision);
        EXPECT_EQ(target.text(), item.text);
        EXPECT_EQ(target.kind(), item.kind);
        // Classification is idempotent: the canonical form is its own canonical form.
        EXPECT_EQ(allowedTarget(decideAccess(Origin::user(), named(target.text()), Purpose::Open, {})), target);
    }
}

struct RefusedCase
{
    TargetReference target;
    RefusalReason reason = RefusalReason::MalformedUrl;
};

/// Refusals that do not depend on who asks: every origin and purpose gets the same reason.
void expectRefusedForEveryone(const std::vector<RefusedCase>& cases)
{
    const Columns columns;
    Consents consents;
    for (const auto* host : {"example.org", "localhost", "127.0.0.1"})
    {
        consents.grant(ConsentKind::PlainHttp, host);
        consents.grant(ConsentKind::PrivateHost, host);
    }
    for (const auto& item : cases)
    {
        const auto cell = both(refuse(item.reason));
        expectCell("user", columns.user, item.target, cell, consents);
        expectCell("local document", columns.local, item.target, cell, consents);
        expectCell("remote document", columns.remote, item.target, cell, consents);
        expectCell("redirect", columns.redirect, item.target, cell, consents);
    }
}

TEST(LibraryAccessPolicy, StreamNamesAndDevicesAreNeverTargets)
{
    const auto colon = RefusalReason::ColonInPath;
    const auto device = RefusalReason::DevicePath;
    expectRefusedForEveryone({
        // A ':' anywhere after the drive prefix.
        {.target = named("C:/dir/x.exe:y.html"), .reason = colon},
        {.target = named(R"(C:\dir\x.trk:Zone.Identifier)"), .reason = colon},
        {.target = named("C:/x.trk::$DATA"), .reason = colon},
        {.target = named("C:/a:b/c.trk"), .reason = colon},
        {.target = named("C::x.trk"), .reason = colon},
        {.target = named("/home/u/a:b.trk"), .reason = colon},
        {.target = named("/C:/x.trk"), .reason = colon},
        {.target = named("//server/share/x.trk:stream"), .reason = colon},
        {.target = named("dir/x.exe:y.html"), .reason = colon},
        {.target = named("x.exe:y.html", "C:/lib"), .reason = colon},
        {.target = named("file:///C:/x.trk:stream"), .reason = colon},
        {.target = named("file:///C:/x.trk%3Astream"), .reason = colon},
        {.target = named("file://server:445/share/x.trk"), .reason = colon},
        {.target = named("file://localhost/C:/x.trk"), .reason = colon},
        {.target = named("jar:file:/C:/x.jar!/y.html:stream"), .reason = colon},
        {.target = named(R"(\\?\C:\x.trk:stream)"), .reason = colon},
        {.target = named("://example.org/x"), .reason = colon},
        {.target = named(":"), .reason = colon},
        {.target = named("1http://example.org/x"), .reason = colon},
        {.target = named(" C:/x.trk"), .reason = colon},
        // A decoded file: path is a path; it is not read again as a URL.
        {.target = named("file:http://example.org/x.trk"), .reason = colon},
        {.target = named("file:///file:%2F%2Fserver/share/x.trk"), .reason = colon},
        // On its own, "name:rest" is a scheme the policy does not know.
        {.target = named("x.exe:y.html"), .reason = RefusalReason::UnsupportedScheme},
        {.target = named("COM1:"), .reason = RefusalReason::UnsupportedScheme},
        // Device and verbatim namespaces, in every spelling.
        {.target = named(R"(\\.\C:\x.trk)"), .reason = device},
        {.target = named("//./C:/x.trk"), .reason = device},
        {.target = named(R"(\/.\C:/x.trk)"), .reason = device},
        {.target = named(R"(\\.\pipe\motrack)"), .reason = device},
        {.target = named(R"(\\.\NUL)"), .reason = device},
        {.target = named("//."), .reason = device},
        {.target = named("///./C:/x.trk"), .reason = device},
        {.target = named("file://./C:/x.trk"), .reason = device},
        {.target = named("file:////./C:/x.trk"), .reason = device},
        {.target = named("file:%5C%5C.%5CC:%5Cx.trk"), .reason = device},
        {.target = named("x.trk", R"(\\.\C:\lib)"), .reason = device},
        // A drive letter without its colon after the prefix, and other verbatim names, are not paths.
        {.target = named(R"(\\?\C\x.trk)"), .reason = device},
        {.target = named(R"(\\?\C:x.trk)"), .reason = device},
        {.target = named(R"(\\?\UNC)"), .reason = device},
        {.target = named(R"(\\?\pipe\motrack)"), .reason = device},
        {.target = named("//?"), .reason = device},
        {.target = named("///?/C:/x.trk"), .reason = device},
        {.target = named("file:///%5C%5C%3F%5CC:%5Cx.trk"), .reason = device},
        // Only one prefix is removed.
        {.target = named(R"(\\?\\\?\C:\x.trk)"), .reason = device},
        {.target = named(R"(\\?\UNC\?\C:\x.trk)"), .reason = device},
        {.target = named(R"(\\?\UNC\.\C:\x.trk)"), .reason = device},
        {.target = named(R"(\??\C:\x.trk)"), .reason = device},
        {.target = named(R"(\??\UNC\server\share\x.trk)"), .reason = device},
        // Reserved names: any case, any segment, with an extension, trailing spaces or dots.
        {.target = named("con"), .reason = device},
        {.target = named("C:/CON"), .reason = device},
        {.target = named("C:NUL"), .reason = device},
        {.target = named("c:con.txt"), .reason = device},
        {.target = named("file:C:NUL"), .reason = device},
        {.target = named("C:/dir/Prn.txt"), .reason = device},
        {.target = named("C:/dir/AUX/x.trk"), .reason = device},
        {.target = named("C:/dir/nul.tar.gz"), .reason = device},
        {.target = named("C:/dir/NUL "), .reason = device},
        {.target = named("C:/dir/NUL ."), .reason = device},
        {.target = named("C:/dir/NUL..."), .reason = device},
        {.target = named("C:/dir/NUL .txt"), .reason = device},
        {.target = named("C:/dir/COM0"), .reason = device},
        {.target = named("C:/dir/com9.trk"), .reason = device},
        {.target = named("C:/dir/LPT5"), .reason = device},
        {.target = named("C:/dir/COM\xC2\xB9"), .reason = device},
        {.target = named("C:/dir/lpt\xC2\xB3.trk"), .reason = device},
        {.target = named("C:/dir/CONIN$"), .reason = device},
        {.target = named("C:/dir/conout$.txt"), .reason = device},
        {.target = named("C:/dir/NUL:stream"), .reason = device},
        {.target = named("/home/u/aux"), .reason = device},
        {.target = named("//server/share/NUL"), .reason = device},
        {.target = named("file:///C:/dir/N%55L"), .reason = device},
        {.target = named("jar:file:/C:/x.jar!/NUL"), .reason = device},
        {.target = named("../NUL", "C:/lib/sub"), .reason = device},
    });

    // Names that merely resemble them are ordinary files.
    for (const auto* text : {"C:/dir/console.trk",
                             "C:/dir/COM10",
                             "C:/dir/COM",
                             "C:/dir/LPT",
                             "C:/dir/nulls.trk",
                             "C:/dir/a.nul",
                             "C:/dir/ NUL",
                             "C:/dir/COM\xC2\xB9\xC2\xB2",
                             "C:/dir/.con",
                             "C:/dir/aux-1.trk"})
    {
        EXPECT_EQ(verdict(decideAccess(Origin::user(), named(text), Purpose::Open, {})), ALLOW) << text;
    }
}

TEST(LibraryAccessPolicy, UrlsAreParsedStrictly)
{
    const auto malformed = RefusalReason::MalformedUrl;
    const auto notAscii = RefusalReason::HostNotAscii;
    const auto userInformation = RefusalReason::UserInformation;
    const auto scheme = RefusalReason::UnsupportedScheme;
    expectRefusedForEveryone({
        // No "//host".
        {.target = named("http:example.org/a"), .reason = malformed},
        {.target = named("http:/example.org/a"), .reason = malformed},
        {.target = named("https://"), .reason = malformed},
        {.target = named("https:///a"), .reason = malformed},
        {.target = named("https:///example.org/a"), .reason = malformed},
        {.target = named("https://?x=1"), .reason = malformed},
        {.target = named("https://#fragment"), .reason = malformed},
        {.target = named("https://:443/a"), .reason = malformed},
        {.target = named("https:"), .reason = malformed},
        // Hosts that are neither a name nor an address.
        {.target = named("https://exa mple.org/a"), .reason = malformed},
        {.target = named("https://exa%6dple.org/a"), .reason = malformed},
        {.target = named("https://%31%32%37.0.0.1/a"), .reason = malformed},
        {.target = named("https://.example.org/a"), .reason = malformed},
        {.target = named("https://example..org/a"), .reason = malformed},
        {.target = named("https://example.org../a"), .reason = malformed},
        {.target = named("https://./a"), .reason = malformed},
        {.target = named("https://exam!ple.org/a"), .reason = malformed},
        {.target = named("https://example.org:80:80/a"), .reason = malformed},
        {.target = named("https://::1/a"), .reason = malformed},
        // Ports.
        {.target = named("https://example.org:0/a"), .reason = malformed},
        {.target = named("https://example.org:65536/a"), .reason = malformed},
        {.target = named("https://example.org:99999/a"), .reason = malformed},
        {.target = named("https://example.org:123456/a"), .reason = malformed},
        {.target = named("https://example.org:8a/a"), .reason = malformed},
        {.target = named("https://example.org:-1/a"), .reason = malformed},
        {.target = named("https://example.org: 80/a"), .reason = malformed},
        {.target = named("https://[::1]:x/a"), .reason = malformed},
        // Percent escapes.
        {.target = named("https://example.org/%zz"), .reason = malformed},
        {.target = named("https://example.org/a%"), .reason = malformed},
        {.target = named("https://example.org/a%2"), .reason = malformed},
        {.target = named("https://example.org/a?b=%g0"), .reason = malformed},
        {.target = named("100% done.trk", "https://example.org/dir/"), .reason = malformed},
        {.target = named("file:///C:/a%zz"), .reason = malformed},
        {.target = named("file:///C:/a%2"), .reason = malformed},
        {.target = named("file:///C:/a%"), .reason = malformed},
        {.target = named("file://ser%76er/share/x.trk"), .reason = malformed},
        // A file: URL has no query.
        {.target = named("file:///C:/x.trk?download=1"), .reason = malformed},
        {.target = named("file://?/C:/x.trk"), .reason = malformed},
        // Internationalized names must arrive in their ASCII form: this library has no Unicode tables.
        {.target = named("https://b\xC3\xBC"
                         "cher.example/a"),
         .reason = notAscii},
        {.target = named("https://127\xE3\x80\x82"
                         "0\xE3\x80\x82"
                         "0\xE3\x80\x82"
                         "1/a"),
         .reason = notAscii},
        {.target = named(
             "https://\xEF\xBD\x8C\xEF\xBD\x8F\xEF\xBD\x83\xEF\xBD\x81\xEF\xBD\x8C\xEF\xBD\x88\xEF\xBD\x8F\xEF\xBD\x93\xEF\xBD\x94/a"),
         .reason = notAscii},
        {.target = named("a.trk", "https://ex\xC3\xA4mple.org/dir/"), .reason = notAscii},
        // User information, wherever the '@' hides.
        {.target = named("https://user@example.org"), .reason = userInformation},
        {.target = named("https://user:pass@word@example.org/a"), .reason = userInformation},
        {.target = named("https://example.org@127.0.0.1/a"), .reason = userInformation},
        {.target = named("https://example.org:443@evil.example/a"), .reason = userInformation},
        {.target = named("https://b\xC3\xBC"
                         "cher@example.org/a"),
         .reason = userInformation},
        {.target = named("a.trk", "https://user:password@example.org/dir/"), .reason = userInformation},
        // Schemes: every one but http, https, file and one jar.
        {.target = named("FTP://example.org/a.trk"), .reason = scheme},
        {.target = named("ftp://user@example.org/a.trk"), .reason = scheme},
        {.target = named("QRC:/a.html"), .reason = scheme},
        {.target = named("qrc:///a.html"), .reason = scheme},
        {.target = named("DATA:text/plain;base64,QQ=="), .reason = scheme},
        {.target = named("data:,"), .reason = scheme},
        {.target = named("unknown:thing"), .reason = scheme},
        {.target = named("ms-settings:display"), .reason = scheme},
        {.target = named("tel:+15555550100"), .reason = scheme},
        {.target = named("vbscript:x"), .reason = scheme},
        {.target = named("view-source:https://example.org/"), .reason = scheme},
        {.target = named("blob:https://example.org/1"), .reason = scheme},
        {.target = named("localhost:8080/a.trk"), .reason = scheme},
        {.target = named("www.example.org:80"), .reason = scheme},
        {.target = named("jar:ftp://example.org/a.jar!/b"), .reason = scheme},
        {.target = named("JAR:JAR:https://example.org/a.jar!/b!/c"), .reason = scheme},
    });

    // A missing scheme is not guessed: the text is a path.
    const auto missing = userTarget("example.org/a.trk");
    EXPECT_EQ(missing.kind(), TargetKind::LocalPath);
    EXPECT_EQ(missing.text(), "example.org/a.trk");
    EXPECT_EQ(userTarget("//example.org/a.trk").kind(), TargetKind::NetworkShare);
}

TEST(LibraryAccessPolicy, TextMustBeUtf8WithoutControlCharacters)
{
    const auto invalid = RefusalReason::InvalidText;
    expectRefusedForEveryone({
        {.target = named("https://example.org/a\0b"sv), .reason = invalid},
        {.target = named("C:/a\0b.trk"sv), .reason = invalid},
        {.target = named("\0"sv), .reason = invalid},
        {.target = named("a.trk", "https://example.org/\0dir"sv), .reason = invalid},
        {.target = named("C:/a\nb.trk"), .reason = invalid},
        {.target = named("\tC:/a.trk"), .reason = invalid},
        {.target = named("https://example.org/a\r\nHost: evil.example"), .reason = invalid},
        {.target = named("ht\ttps://example.org/a"), .reason = invalid},
        {.target = named("C:/a\x1F.trk"), .reason = invalid},
        {.target = named("C:/a\x7F.trk"), .reason = invalid},
        {.target = named("C:/a\xC2\x85.trk"), .reason = invalid},        // U+0085, a C1 control
        {.target = named("C:/a\xC2\x9F.trk"), .reason = invalid},        // U+009F
        {.target = named("C:/\xFF.trk"), .reason = invalid},             // not UTF-8
        {.target = named("C:/\xC3"), .reason = invalid},                 // truncated
        {.target = named("C:/\xC3(.trk"), .reason = invalid},            // bad continuation
        {.target = named("C:/\xC0\xAF.trk"), .reason = invalid},         // overlong '/'
        {.target = named("C:/\xE0\x80\xAF.trk"), .reason = invalid},     // overlong '/'
        {.target = named("C:/\xED\xA0\x80.trk"), .reason = invalid},     // a surrogate
        {.target = named("C:/\xF4\x90\x80\x80.trk"), .reason = invalid}, // beyond U+10FFFF
        {.target = named("C:/\xF8\x88\x80\x80\x80.trk"), .reason = invalid},
        {.target = named("C:/\x80.trk"), .reason = invalid},
        // The same after a file: URL is decoded.
        {.target = named("file:///C:/a%00b.trk"), .reason = invalid},
        {.target = named("file:///C:/a%0Ab.trk"), .reason = invalid},
        {.target = named("file:///C:/a%7Fb.trk"), .reason = invalid},
        {.target = named("file:///C:/%C2%85.trk"), .reason = invalid},
        {.target = named("file:///C:/%FF.trk"), .reason = invalid},
        {.target = named("file:///C:/%C3"), .reason = invalid},
        {.target = named("file:///C:/%C0%AF.trk"), .reason = invalid},
        // Nothing is named.
        {.target = named(""), .reason = RefusalReason::EmptyTarget},
        {.target = named("file:"), .reason = RefusalReason::EmptyTarget},
        {.target = named("file://"), .reason = RefusalReason::EmptyTarget},
        {.target = named("FILE:#fragment"), .reason = RefusalReason::EmptyTarget},
        {.target = named("jar:"), .reason = RefusalReason::EmptyTarget},
        {.target = named("jar:file:"), .reason = RefusalReason::EmptyTarget},
    });
    // U+00A0 and U+FFFD are text, and so is every character beyond the controls.
    for (const auto* text : {"C:/a\xC2\xA0.trk", "C:/a\xEF\xBF\xBD.trk", "C:/\xF0\x9F\x98\x80.trk", "C:/\xF4\x8F\xBF\xBF.trk", "C:/ ~.trk"})
    {
        EXPECT_EQ(targetText(decideAccess(Origin::user(), named(text), Purpose::Open, {})), text);
    }
}

// Hosts.

struct HostCase
{
    std::string_view written;
    std::string_view canonical;
};

/// The canonical host and its class by spelling, for "http://<written>/": a user string, so every form is allowed.
std::pair<std::string, std::optional<AddressClass>> hostOf(std::string_view written)
{
    const auto decision = decideAccess(Origin::user(), named("https://" + std::string(written) + "/a.trk"), Purpose::Open, {});
    if (const auto* allowed = std::get_if<Allowed>(&decision))
    {
        return {allowed->target.host(), allowed->target.literalHostClass()};
    }
    return {verdict(decision), std::nullopt};
}

TEST(LibraryAccessPolicy, PrivateHostsInEveryLiteralForm)
{
    const std::vector<HostCase> privateHosts = {
        // 127/8, in every notation the connection layer accepts.
        {.written = "127.0.0.1", .canonical = "127.0.0.1"},
        {.written = "127.1", .canonical = "127.0.0.1"},
        {.written = "127.0.1", .canonical = "127.0.0.1"},
        {.written = "2130706433", .canonical = "127.0.0.1"},
        {.written = "0x7f000001", .canonical = "127.0.0.1"},
        {.written = "0X7F000001", .canonical = "127.0.0.1"},
        {.written = "017700000001", .canonical = "127.0.0.1"},
        {.written = "0x7F.0.0.1", .canonical = "127.0.0.1"},
        {.written = "0177.0.0.1", .canonical = "127.0.0.1"},
        {.written = "0177.0x0.0.01", .canonical = "127.0.0.1"},
        {.written = "0x7f.1", .canonical = "127.0.0.1"},
        {.written = "127.0x1", .canonical = "127.0.0.1"},
        {.written = "127.000.000.001", .canonical = "127.0.0.1"},
        {.written = "127.0.0.1.", .canonical = "127.0.0.1"},
        {.written = "127.255.255.254", .canonical = "127.255.255.254"},
        {.written = "127.0.0.0", .canonical = "127.0.0.0"},
        {.written = "127.65535", .canonical = "127.0.255.255"},
        // 10/8.
        {.written = "10.0.0.1", .canonical = "10.0.0.1"},
        {.written = "10.255.255.255", .canonical = "10.255.255.255"},
        {.written = "0xa.0.0.1", .canonical = "10.0.0.1"},
        {.written = "012.0.0.1", .canonical = "10.0.0.1"},
        {.written = "167772161", .canonical = "10.0.0.1"},
        {.written = "10.1", .canonical = "10.0.0.1"},
        // 172.16/12.
        {.written = "172.16.0.1", .canonical = "172.16.0.1"},
        {.written = "172.31.255.255", .canonical = "172.31.255.255"},
        {.written = "0xAC.0x10.0.1", .canonical = "172.16.0.1"},
        {.written = "172.1048577", .canonical = "172.16.0.1"},
        // 192.168/16.
        {.written = "192.168.0.1", .canonical = "192.168.0.1"},
        {.written = "192.168.255.255", .canonical = "192.168.255.255"},
        {.written = "0xC0A80001", .canonical = "192.168.0.1"},
        {.written = "3232235521", .canonical = "192.168.0.1"},
        {.written = "192.168.1", .canonical = "192.168.0.1"},
        {.written = "0300.0250.0.1", .canonical = "192.168.0.1"},
        // 169.254/16.
        {.written = "169.254.169.254", .canonical = "169.254.169.254"},
        {.written = "169.254.0.0", .canonical = "169.254.0.0"},
        {.written = "0xA9FEA9FE", .canonical = "169.254.169.254"},
        {.written = "2852039166", .canonical = "169.254.169.254"},
        // 0.0.0.0.
        {.written = "0.0.0.0", .canonical = "0.0.0.0"},
        {.written = "0", .canonical = "0.0.0.0"},
        {.written = "0x0", .canonical = "0.0.0.0"},
        {.written = "0x", .canonical = "0.0.0.0"},
        {.written = "00", .canonical = "0.0.0.0"},
        {.written = "0.0", .canonical = "0.0.0.0"},
        {.written = "0.", .canonical = "0.0.0.0"},
        // ::1 and the unspecified address.
        {.written = "[::1]", .canonical = "[::1]"},
        {.written = "[0:0:0:0:0:0:0:1]", .canonical = "[::1]"},
        {.written = "[0000:0000:0000:0000:0000:0000:0000:0001]", .canonical = "[::1]"},
        {.written = "[::0001]", .canonical = "[::1]"},
        {.written = "[0::1]", .canonical = "[::1]"},
        {.written = "[::0:1]", .canonical = "[::1]"},
        {.written = "[::0.0.0.1]", .canonical = "[::1]"},
        {.written = "[::1%25lo]", .canonical = "[::1%25lo]"},
        {.written = "[::]", .canonical = "[::]"},
        {.written = "[0:0:0:0:0:0:0:0]", .canonical = "[::]"},
        // fe80::/10, also scoped.
        {.written = "[fe80::1]", .canonical = "[fe80::1]"},
        {.written = "[FE80::ABCD]", .canonical = "[fe80::abcd]"},
        {.written = "[fe80::]", .canonical = "[fe80::]"},
        {.written = "[fe80:0:0:0:1:2:3:4]", .canonical = "[fe80::1:2:3:4]"},
        {.written = "[fe80::1%25eth0]", .canonical = "[fe80::1%25eth0]"},
        {.written = "[fe80::1%25Wi-Fi_2.4~x]", .canonical = "[fe80::1%25Wi-Fi_2.4~x]"},
        {.written = "[febf:ffff:ffff:ffff:ffff:ffff:ffff:ffff]", .canonical = "[febf:ffff:ffff:ffff:ffff:ffff:ffff:ffff]"},
        // fc00::/7.
        {.written = "[fc00::1]", .canonical = "[fc00::1]"},
        {.written = "[fd12:3456:789a::1]", .canonical = "[fd12:3456:789a::1]"},
        {.written = "[FDFF:FFFF:FFFF:FFFF:FFFF:FFFF:FFFF:FFFF]", .canonical = "[fdff:ffff:ffff:ffff:ffff:ffff:ffff:ffff]"},
        // IPv4-mapped forms of the IPv4 ranges.
        {.written = "[::ffff:127.0.0.1]", .canonical = "[::ffff:127.0.0.1]"},
        {.written = "[::ffff:7f00:1]", .canonical = "[::ffff:127.0.0.1]"},
        {.written = "[::FFFF:7F00:0001]", .canonical = "[::ffff:127.0.0.1]"},
        {.written = "[0:0:0:0:0:ffff:127.0.0.1]", .canonical = "[::ffff:127.0.0.1]"},
        {.written = "[0:0:0:0:0:ffff:7f00:1]", .canonical = "[::ffff:127.0.0.1]"},
        {.written = "[::ffff:10.0.0.1]", .canonical = "[::ffff:10.0.0.1]"},
        {.written = "[::ffff:a00:1]", .canonical = "[::ffff:10.0.0.1]"},
        {.written = "[::ffff:172.16.0.1]", .canonical = "[::ffff:172.16.0.1]"},
        {.written = "[::ffff:192.168.1.1]", .canonical = "[::ffff:192.168.1.1]"},
        {.written = "[::ffff:c0a8:101]", .canonical = "[::ffff:192.168.1.1]"},
        {.written = "[::ffff:169.254.169.254]", .canonical = "[::ffff:169.254.169.254]"},
        {.written = "[::ffff:a9fe:a9fe]", .canonical = "[::ffff:169.254.169.254]"},
        {.written = "[::ffff:0.0.0.0]", .canonical = "[::ffff:0.0.0.0]"},
        {.written = "[::ffff:0:0]", .canonical = "[::ffff:0.0.0.0]"},
        // localhost, *.localhost and *.local, and their trailing-dot forms.
        {.written = "localhost", .canonical = "localhost"},
        {.written = "LOCALHOST", .canonical = "localhost"},
        {.written = "LocalHost.", .canonical = "localhost."},
        {.written = "a.localhost", .canonical = "a.localhost"},
        {.written = "A.B.Localhost.", .canonical = "a.b.localhost."},
        {.written = "printer.local", .canonical = "printer.local"},
        {.written = "Printer.LOCAL.", .canonical = "printer.local."},
        {.written = "x.y.local", .canonical = "x.y.local"},
        {.written = "xn--bcher-kva.local", .canonical = "xn--bcher-kva.local"},
    };
    for (const auto& host : privateHosts)
    {
        const auto [canonical, hostClass] = hostOf(host.written);
        EXPECT_EQ(canonical, host.canonical) << host.written;
        EXPECT_EQ(hostClass, AddressClass::Private) << host.written;
    }

    // The neighbours of each range, and names that only resemble the listed ones, are public.
    const std::vector<HostCase> publicHosts = {
        {.written = "126.255.255.255", .canonical = "126.255.255.255"},
        {.written = "128.0.0.0", .canonical = "128.0.0.0"},
        {.written = "9.255.255.255", .canonical = "9.255.255.255"},
        {.written = "11.0.0.0", .canonical = "11.0.0.0"},
        {.written = "172.15.255.255", .canonical = "172.15.255.255"},
        {.written = "172.32.0.0", .canonical = "172.32.0.0"},
        {.written = "192.167.255.255", .canonical = "192.167.255.255"},
        {.written = "192.169.0.0", .canonical = "192.169.0.0"},
        {.written = "169.253.255.255", .canonical = "169.253.255.255"},
        {.written = "169.255.0.0", .canonical = "169.255.0.0"},
        {.written = "0.0.0.1", .canonical = "0.0.0.1"},
        {.written = "1", .canonical = "0.0.0.1"},
        {.written = "8.8.8.8", .canonical = "8.8.8.8"},
        {.written = "0x08080808", .canonical = "8.8.8.8"},
        {.written = "255.255.255.255", .canonical = "255.255.255.255"},
        {.written = "4294967295", .canonical = "255.255.255.255"},
        {.written = "1.2.3.0x", .canonical = "1.2.3.0"},
        {.written = "[::2]", .canonical = "[::2]"},
        {.written = "[::1:0]", .canonical = "[::1:0]"},
        {.written = "[1::]", .canonical = "[1::]"},
        {.written = "[2001:db8::1]", .canonical = "[2001:db8::1]"},
        {.written = "[2001:DB8:0:0:1:0:0:1]", .canonical = "[2001:db8::1:0:0:1]"},
        {.written = "[2001:db8:0:1:1:1:1:1]", .canonical = "[2001:db8:0:1:1:1:1:1]"},
        {.written = "[2001:0:0:1:0:0:0:1]", .canonical = "[2001:0:0:1::1]"},
        {.written = "[1:2:3:4:5:6:7:8]", .canonical = "[1:2:3:4:5:6:7:8]"},
        {.written = "[1:2:3:4:5:6:1.2.3.4]", .canonical = "[1:2:3:4:5:6:102:304]"},
        {.written = "[2001:db8::127.0.0.1]", .canonical = "[2001:db8::7f00:1]"},
        {.written = "[fe7f::1]", .canonical = "[fe7f::1]"},
        {.written = "[fec0::1]", .canonical = "[fec0::1]"},
        {.written = "[fbff::1]", .canonical = "[fbff::1]"},
        {.written = "[fe00::1]", .canonical = "[fe00::1]"},
        {.written = "[::ffff:8.8.8.8]", .canonical = "[::ffff:8.8.8.8]"},
        {.written = "[::ffff:808:808]", .canonical = "[::ffff:8.8.8.8]"},
        {.written = "[::fffe:7f00:1]", .canonical = "[::fffe:7f00:1]"},
        {.written = "[2001:db8::1%25eth0]", .canonical = "[2001:db8::1%25eth0]"},
        {.written = "example.org", .canonical = "example.org"},
        {.written = "local", .canonical = "local"},
        {.written = "local.", .canonical = "local."},
        {.written = "mylocal", .canonical = "mylocal"},
        {.written = "notlocalhost", .canonical = "notlocalhost"},
        {.written = "localhost.example.org", .canonical = "localhost.example.org"},
        {.written = "example.local.org", .canonical = "example.local.org"},
        {.written = "localhost-1", .canonical = "localhost-1"},
        {.written = "1e3.example", .canonical = "1e3.example"},
        {.written = "1.2.3.4.example", .canonical = "1.2.3.4.example"},
        {.written = "0x7f.example", .canonical = "0x7f.example"},
        {.written = "127.0.0.1.nip.example", .canonical = "127.0.0.1.nip.example"},
    };
    for (const auto& host : publicHosts)
    {
        const auto [canonical, hostClass] = hostOf(host.written);
        EXPECT_EQ(canonical, host.canonical) << host.written;
        EXPECT_EQ(hostClass, AddressClass::Public) << host.written;
    }

    // A host whose last label is a number is an address or nothing; it is never looked up as a name.
    const auto malformed = refuse(RefusalReason::MalformedUrl);
    for (const auto* host : {"1.2.3.4.5",
                             "256.1.1.1",
                             "1.2.3.256",
                             "1.2.65536",
                             "1.16777216",
                             "4294967296",
                             "0x100000000",
                             "99999999999999999999999999",
                             "09.1.1.1",
                             "1.2.3.08",
                             "0x7g.1",
                             "a.b.1",
                             "example.0x10",
                             "1..2",
                             "1.2.3.4..",
                             "127.0.0.1:80:80",
                             // IPv6.
                             "[::1",
                             "[::1]x",
                             "[]",
                             "[:]",
                             "[:::1]",
                             "[::1::]",
                             "[1::2::3]",
                             "[1:2:3:4:5:6:7]",
                             "[1:2:3:4:5:6:7:8:9]",
                             "[1:2:3:4:5:6:7::8]",
                             "[12345::]",
                             "[g::1]",
                             "[1:]",
                             "[:1]",
                             "[::1%eth0]",
                             "[::1%25]",
                             "[::1%25eth 0]",
                             "[::1%25a%25b]",
                             "[::ffff:256.0.0.1]",
                             "[::ffff:1.2.3]",
                             "[::ffff:1.2.3.4.5]",
                             "[::ffff:01.2.3.4]",
                             "[::ffff:1.2.3.4:1]",
                             "[1:2:3:4:5:6:7:1.2.3.4]",
                             "[::0x7f.1]",
                             "[::1.2.3.]",
                             "[v1.fe80::a]",
                             // Names.
                             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.example"})
    {
        EXPECT_EQ(hostOf(host).first, malformed) << host;
    }
    const std::string label63(limits::MAX_HOST_LABEL_BYTES, 'a');
    EXPECT_EQ(hostOf(label63 + ".example").second, AddressClass::Public);
    const auto name253 = label63 + "." + label63 + "." + label63 + "." + std::string(61, 'a');
    ASSERT_EQ(name253.size(), limits::MAX_HOST_BYTES);
    EXPECT_EQ(hostOf(name253).second, AddressClass::Public);
    EXPECT_EQ(hostOf(name253 + ".").second, AddressClass::Public);
    EXPECT_EQ(hostOf(name253 + "a").first, malformed);
}

TEST(LibraryAccessPolicy, ARefusedHostStaysRefusedInEverySpelling)
{
    // What a document from the web may not reach, it may not reach under another name for the same address.
    const Columns columns;
    Consents consents;
    consents.grant(ConsentKind::PlainHttp, "127.0.0.1");
    consents.grant(ConsentKind::PrivateHost, "127.0.0.1");
    const std::vector<std::string_view> hosts = {"127.0.0.1",
                                                 "127.1",
                                                 "127.0.1",
                                                 "2130706433",
                                                 "0x7f000001",
                                                 "0X7F.0.0.1",
                                                 "0177.0.0.1",
                                                 "017700000001",
                                                 "0x7f.1",
                                                 "127.0.0.1.",
                                                 "[::1]",
                                                 "[0:0:0:0:0:0:0:1]",
                                                 "[::ffff:127.0.0.1]",
                                                 "[::ffff:7f00:1]",
                                                 "localhost",
                                                 "LOCALHOST.",
                                                 "evil.localhost",
                                                 "0",
                                                 "0.0.0.0",
                                                 "[::]",
                                                 "10.0.0.1",
                                                 "167772161",
                                                 "192.168.0.1",
                                                 "0xC0A80001",
                                                 "169.254.169.254",
                                                 "172.16.0.1",
                                                 "[fe80::1]",
                                                 "[fe80::1%25eth0]",
                                                 "[fd00::1]",
                                                 "printer.local"};
    for (const auto host : hosts)
    {
        for (const auto* scheme : {"http", "https", "HTTPS", "jar:https"})
        {
            for (const auto* port : {"", ":80", ":443", ":8080"})
            {
                const auto url = std::string(scheme) + "://" + std::string(host) + port + "/a.trk";
                const auto cell = both(refuse(RefusalReason::PrivateHost));
                expectCell("remote document", columns.remote, named(url), cell, consents);
                expectCell("redirect", columns.redirect, named(url), cell, consents);
                expectCell("remote document", columns.remote, named("a.trk", url), cell, consents);
            }
        }
    }
}

TEST(LibraryAccessPolicy, ARefusedPathStaysRefusedInEverySpelling)
{
    const Columns columns;
    struct Spellings
    {
        std::string_view canonical;
        Cell local;
        Cell remote;
        Cell redirect;
        std::vector<std::string_view> written;
    };
    const auto notWeb = both(refuse(RefusalReason::RedirectNotWeb));
    const std::vector<Spellings> groups = {
        {.canonical = "C:/Users/student/x.trk",
         .local = both(ALLOW),
         .remote = browseOpen(refuse(RefusalReason::LocalTargetNotBrowsed), CONFIRM_LOCAL_PATH),
         .redirect = notWeb,
         .written = {"C:/Users/student/x.trk",
                     R"(C:\Users\student\x.trk)",
                     R"(C:\Users/student\x.trk)",
                     "file:/C:/Users/student/x.trk",
                     "file:///C:/Users/student/x.trk",
                     "FILE:///C:/Users/student/x.trk",
                     "file:C:/Users/student/x.trk",
                     R"(file:C:\Users\student\x.trk)",
                     "file:///C%3A/Users/student/x.trk",
                     "file:///C:%2FUsers%2Fstudent%2Fx.trk",
                     "file:///C:%5CUsers%5Cstudent%5Cx.trk",
                     "file:///%43:/%55sers/student/x%2Etrk",
                     "file:///C:/Users/student/x.trk#fragment",
                     R"(\\?\C:\Users\student\x.trk)",
                     "//?/C:/Users/student/x.trk",
                     "file:%5C%5C%3F%5CC:%5CUsers%5Cstudent%5Cx.trk"}},
        {.canonical = "C:/Users/student/a.zip!/x.html",
         .local = both(ALLOW),
         .remote = browseOpen(refuse(RefusalReason::LocalTargetNotBrowsed), CONFIRM_LOCAL_PATH),
         .redirect = notWeb,
         .written = {"jar:file:/C:/Users/student/a.zip!/x.html",
                     "JAR:FILE:///C:/Users/student/a.zip!/x.html",
                     "jar:C:/Users/student/a.zip!/x.html",
                     R"(jar:file:C:\Users\student\a.zip!\x.html)",
                     "jar:file:///C:/Users/student/a%2Ezip%21/x.html",
                     R"(jar:\\?\C:\Users\student\a.zip!/x.html)"}},
        {.canonical = "//attacker/share/x.trk",
         .local = browseOpen(refuse(RefusalReason::ShareNotBrowsed), CONFIRM_SHARE),
         .remote = browseOpen(refuse(RefusalReason::ShareNotBrowsed), CONFIRM_SHARE_DEFAULT_CANCEL),
         .redirect = notWeb,
         .written = {R"(\\attacker\share\x.trk)",
                     "//attacker/share/x.trk",
                     R"(\/attacker\share/x.trk)",
                     R"(/\attacker/share\x.trk)",
                     "file://attacker/share/x.trk",
                     "FILE://attacker/share/x.trk",
                     "file:////attacker/share/x.trk",
                     R"(file:\\attacker\share\x.trk)",
                     "file:%5C%5Cattacker%5Cshare%5Cx.trk",
                     "file:%5c%5cattacker%5cshare%5cx.trk",
                     "file:%2F%2Fattacker%2Fshare%2Fx.trk",
                     "file://attacker/share%2Fx.trk",
                     "file://attacker/share/x.trk#fragment",
                     R"(\\?\UNC\attacker\share\x.trk)",
                     R"(\\?\unc\attacker\share\x.trk)",
                     "//?/UNC/attacker/share/x.trk",
                     "file:%5C%5C%3F%5CUNC%5Cattacker%5Cshare%5Cx.trk",
                     "jar:file://attacker/share/x.trk"}},
    };
    for (const auto& group : groups)
    {
        for (const auto written : group.written)
        {
            const auto target = named(written);
            EXPECT_EQ(targetText(decideAccess(columns.user, target, Purpose::Open, {})), group.canonical) << written;
            expectCell("local document", columns.local, target, group.local);
            expectCell("remote document", columns.remote, target, group.remote);
            expectCell("redirect", columns.redirect, target, group.redirect);
            // The same spelling as a document's target below a web base. A target that OSP's rule takes for absolute
            // (a leading separator or ":/") ignores the base. Any other is a relative reference: it stays, undecoded,
            // on the collection's own host.
            const auto below = named(written, "https://example.org/dir/");
            if (written.starts_with('/') || written.starts_with('\\') || library::forwardSlash(written).contains(":/"))
            {
                expectCell("remote document", columns.remote, below, group.remote);
            }
            else
            {
                expectCell("remote document", columns.remote, below, both(ALLOW));
                EXPECT_EQ(allowedTarget(decideAccess(columns.remote, below, Purpose::Open, {})).host(), "example.org") << written;
            }
            EXPECT_EQ(targetText(decideAccess(columns.remote, target, Purpose::Open, {})), group.canonical) << written;
        }
    }
}

// Issue #301.

std::string readLibraryFixture(std::string_view fileName)
{
    std::ifstream stream(motrack::utf8Path(MOTRACK_FIXTURES) / "library" / fileName, std::ios::binary);
    if (!stream)
    {
        throw std::runtime_error("missing fixture " + std::string(fileName));
    }
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

struct FixtureExpectation
{
    std::string_view resource;
    Cell remote;
    Cell local;
    Cell redirect;
    std::string_view text; ///< The canonical target, where one exists.
};

TEST(LibraryAccessPolicy, Issue301TargetsOfARemoteCollection)
{
    const auto document = library::loadCollection(readLibraryFixture("collection-paths.xml"));
    ASSERT_TRUE(document.has_value());
    const auto& root = document->root;
    ASSERT_EQ(root.children.size(), 5U);
    // The collection was fetched from the web; its base path is https://example.org/dir/.
    const std::string_view documentUrl = "https://example.org/dir/collection-paths.xml";
    const Columns columns;
    const auto remote = Origin::remoteDocument(userTarget(documentUrl), AddressClass::Public);

    const auto leftOrigin = both(refuse(RefusalReason::LeftOrigin));
    const auto notWeb = both(refuse(RefusalReason::RedirectNotWeb));
    const auto localPath = browseOpen(refuse(RefusalReason::LocalTargetNotBrowsed), CONFIRM_LOCAL_PATH);
    const std::vector<FixtureExpectation> expectations = {
        // "../../../../Windows/win.ini" resolves to the relative "Windows/win.ini": the remote origin is lost.
        {.resource = "Climbs past the host", .remote = leftOrigin, .local = leftOrigin, .redirect = leftOrigin, .text = ""},
        // "\\attacker\share\x.trk": never fetched to describe the node; opening asks, with Cancel as the default.
        {.resource = "Network share",
         .remote = browseOpen(refuse(RefusalReason::ShareNotBrowsed), CONFIRM_SHARE_DEFAULT_CANCEL),
         .local = browseOpen(refuse(RefusalReason::ShareNotBrowsed), CONFIRM_SHARE),
         .redirect = notWeb,
         .text = "//attacker/share/x.trk"},
        // "file:/C:/Users/student/x.trk": opening asks, showing the path.
        {.resource = "File URL", .remote = localPath, .local = both(ALLOW), .redirect = notWeb, .text = "C:/Users/student/x.trk"},
        // "https://other.example.org/x.trk": another public host is an ordinary web target.
        {.resource = "Another host",
         .remote = both(ALLOW),
         .local = both(ALLOW),
         .redirect = both(ALLOW),
         .text = "https://other.example.org/x.trk"},
        // "&x=../../evil" is appended to the ComPADRE query: it stays a query on that host. Encoding the value is
        // I6.4's rule for composing the request.
        {.resource = "Query parameters appended raw",
         .remote = both(ALLOW),
         .local = both(ALLOW),
         .redirect = both(ALLOW),
         .text = "https://www.compadre.org/osp/services/REST/osp_tracker.cfm?OSPType=Tracker&x=../../evil"},
    };
    ASSERT_EQ(expectations.size(), root.children.size());
    for (std::size_t index = 0; index < expectations.size(); ++index)
    {
        const auto& resource = root.children[index];
        const auto& expected = expectations[index];
        ASSERT_EQ(resource.name, expected.resource);
        const std::array<const library::Resource*, 2> lineage = {&root, &resource};
        const auto base = library::browserBasePath(lineage, documentUrl);
        const auto target = named(resource.target, base);
        expectCell("remote document", remote, target, expected.remote);
        expectCell("local document", columns.local, target, expected.local);
        expectCell("redirect", columns.redirect, target, expected.redirect);
        EXPECT_EQ(targetText(decideAccess(remote, target, Purpose::Open, {})), expected.text);
        // What L1's browser path gives is judged the same way when it is passed on its own.
        const auto absolute = library::browserAbsoluteTarget(lineage, documentUrl);
        const auto resolved = absolute.value_or(std::string());
        ASSERT_FALSE(resolved.empty());
        expectCell("remote document, resolved", remote, named(resolved), expected.remote);
    }

    // The File URL resource's page: "jar:file:/C:/x.jar!/y.html".
    const auto& fileUrl = root.children[2];
    const std::array<const library::Resource*, 2> lineage = {&root, &fileUrl};
    const auto pageBase = library::browserBasePath(lineage, documentUrl);
    const auto page = named(fileUrl.htmlPath, pageBase);
    expectCell("remote document", remote, page, localPath);
    EXPECT_EQ(targetText(decideAccess(remote, page, Purpose::Open, {})), "C:/x.jar!/y.html");

    // The query stays on ComPADRE's host.
    const auto query = allowedTarget(decideAccess(remote, named("&x=../../evil", root.children[4].basePath), Purpose::Browse, {}));
    EXPECT_EQ(query.host(), "www.compadre.org");
    EXPECT_EQ(query.kind(), TargetKind::Web);

    // The same collection with nothing automatic: no fixture that is not an https: URL is ever allowed for browse.
    for (const auto& resource : root.children)
    {
        const std::array<const library::Resource*, 2> chain = {&root, &resource};
        const auto decision =
            decideAccess(remote, named(resource.target, library::browserBasePath(chain, documentUrl)), Purpose::Browse, {});
        if (const auto* allowed = std::get_if<Allowed>(&decision))
        {
            EXPECT_EQ(allowed->target.scheme(), WebScheme::Https) << resource.name;
        }
    }
}

TEST(LibraryAccessPolicy, Issue301TargetsNamedInTheReport)
{
    // The cases the issue lists, against its base https://example.org/dir/, for a document fetched from there.
    const auto remote = Origin::recordedRemoteDocument("https://example.org/dir/collection.xml", AddressClass::Public);
    const std::string_view base = "https://example.org/dir/";
    expectCell("remote", remote, named("../../../../Windows/win.ini", base), both(refuse(RefusalReason::LeftOrigin)));
    expectCell("remote",
               remote,
               named(R"(\\attacker\share\x.trk)", base),
               browseOpen(refuse(RefusalReason::ShareNotBrowsed), CONFIRM_SHARE_DEFAULT_CANCEL));
    const auto localPath = browseOpen(refuse(RefusalReason::LocalTargetNotBrowsed), CONFIRM_LOCAL_PATH);
    for (const auto* target :
         {"file:/C:/Users/x.trk", "file:///etc/passwd", "jar:file:/C:/x.jar!/y.trk", "jar:file:/C:/x.jar!/y.html", "C:/x.trk"})
    {
        expectCell("remote", remote, named(target, base), localPath);
    }
    // A ComPADRE tree target is appended to the record query and cannot leave its host.
    const std::string_view records = "https://www.compadre.org/osp/services/REST/osp_tracker.cfm?OSPType=Tracker";
    for (const auto* parameter : {"&OSPSubject=223", "&x=../../evil", "&x=//attacker/share", R"(&x=\\attacker\share)", "&x=@evil.example"})
    {
        const auto target = allowedTarget(decideAccess(remote, named(parameter, records), Purpose::Browse, {}));
        EXPECT_EQ(target.host(), "www.compadre.org") << parameter;
        EXPECT_TRUE(target.text().starts_with(records)) << target.text();
    }
    // OSP takes a target with ":/" anywhere for absolute, so this one is not appended to the query. On its own it
    // is no URL either: it is a path with a ':' in it.
    expectCell("remote", remote, named("&x=file:///C:/x", records), both(refuse(RefusalReason::ColonInPath)));
}

// Redirects.

TEST(LibraryAccessPolicy, RedirectChainsAreJudgedHopByHop)
{
    Consents consents;
    consents.grant(ConsentKind::PlainHttp, "example.org");
    auto target = userTarget("https://example.org/0");
    EXPECT_EQ(target.redirectsFollowed(), 0U);
    // Five redirects are followed; each hop's count comes from the hop before it.
    for (unsigned hop = 1; hop <= limits::MAX_REDIRECTS; ++hop)
    {
        const auto origin = Origin::redirect(target, AddressClass::Public);
        EXPECT_EQ(origin.redirectsFollowed(), hop - 1);
        const auto location = "https://hop" + std::to_string(hop) + ".example.org/next";
        const auto decision = decideAccess(origin, named(location), Purpose::Open, consents);
        ASSERT_EQ(verdict(decision), ALLOW) << hop;
        target = allowedTarget(decision);
        EXPECT_EQ(target.redirectsFollowed(), hop);
        EXPECT_EQ(target.text(), location);
        EXPECT_EQ(target.purpose(), Purpose::Open);
    }
    // The sixth is refused, whatever it names.
    const auto sixth = Origin::redirect(target, AddressClass::Public);
    const auto tooMany = both(refuse(RefusalReason::TooManyRedirects));
    for (const auto* location : {"https://example.org/final", "https://hop5.example.org/next", "http://example.org/", "file:///C:/x", ""})
    {
        expectCell("sixth redirect", sixth, named(location), tooMany, consents);
    }
    const std::string tooLong(limits::MAX_TARGET_BYTES + 1, 'a');
    expectCell("sixth redirect", sixth, named(tooLong), tooMany, consents);

    // A target that was not reached by a redirect starts a new count.
    EXPECT_EQ(allowedTarget(decideAccess(Origin::user(), named(target.text()), Purpose::Open, {})).redirectsFollowed(), 0U);
}

TEST(LibraryAccessPolicy, ARedirectLeadsOnlyToTheWeb)
{
    Consents consents;
    consents.grant(ConsentKind::PlainHttp, "example.org");
    consents.grant(ConsentKind::PrivateHost, "localhost");
    const auto fromHttps = Origin::redirect(userTarget("https://example.org/start"), AddressClass::Public);
    const auto fromHttp = Origin::redirect(userTarget("http://example.org/start"), AddressClass::Public);
    struct Location
    {
        std::string_view location;
        std::string fromHttps;
        std::string fromHttp;
    };
    const auto notWeb = refuse(RefusalReason::RedirectNotWeb);
    const auto scheme = refuse(RefusalReason::UnsupportedScheme);
    const auto privateHost = refuse(RefusalReason::PrivateHost);
    const auto leftOrigin = refuse(RefusalReason::LeftOrigin);
    const std::vector<Location> locations = {
        {.location = "https://example.org/next", .fromHttps = std::string(ALLOW), .fromHttp = std::string(ALLOW)},
        {.location = "https://cdn.example.net/file.trz", .fromHttps = std::string(ALLOW), .fromHttp = std::string(ALLOW)},
        // https: to http: is never followed; http: to http: only to a host with consent.
        {.location = "http://example.org/next", .fromHttps = refuse(RefusalReason::InsecureDowngrade), .fromHttp = std::string(ALLOW)},
        {.location = "HTTP://EXAMPLE.ORG:80/next", .fromHttps = refuse(RefusalReason::InsecureDowngrade), .fromHttp = std::string(ALLOW)},
        {.location = "http://cdn.example.net/file.trz",
         .fromHttps = refuse(RefusalReason::InsecureDowngrade),
         .fromHttp = refuse(RefusalReason::RedirectWithoutConsent)},
        // Every scheme that is not http(s).
        {.location = "file:///C:/Windows/win.ini", .fromHttps = notWeb, .fromHttp = notWeb},
        {.location = "file:///etc/passwd", .fromHttps = notWeb, .fromHttp = notWeb},
        {.location = "file://attacker/share/x.trk", .fromHttps = notWeb, .fromHttp = notWeb},
        {.location = "jar:file:/C:/x.jar!/y.html", .fromHttps = notWeb, .fromHttp = notWeb},
        {.location = "data:text/html,<script>x</script>", .fromHttps = scheme, .fromHttp = scheme},
        {.location = "qrc:/x.html", .fromHttps = scheme, .fromHttp = scheme},
        {.location = "ftp://example.org/x.trk", .fromHttps = scheme, .fromHttp = scheme},
        {.location = "javascript:alert(1)", .fromHttps = scheme, .fromHttp = scheme},
        {.location = "smb://attacker/share/x.trk", .fromHttps = scheme, .fromHttp = scheme},
        // Paths, shares and devices.
        {.location = R"(\\attacker\share\x.trk)", .fromHttps = notWeb, .fromHttp = notWeb},
        {.location = R"(C:\Windows\win.ini)", .fromHttps = notWeb, .fromHttp = notWeb},
        {.location = "NUL", .fromHttps = refuse(RefusalReason::DevicePath), .fromHttp = refuse(RefusalReason::DevicePath)},
        {.location = R"(\\.\pipe\x)", .fromHttps = refuse(RefusalReason::DevicePath), .fromHttp = refuse(RefusalReason::DevicePath)},
        // A Location that is not absolute must be resolved by the transport (RFC 3986) before it is judged: as
        // text it is a share, a path or nothing.
        {.location = "//cdn.example.net/file.trz", .fromHttps = notWeb, .fromHttp = notWeb},
        {.location = "/next", .fromHttps = notWeb, .fromHttp = notWeb},
        {.location = "next", .fromHttps = leftOrigin, .fromHttp = leftOrigin},
        {.location = "../next", .fromHttps = leftOrigin, .fromHttp = leftOrigin},
        {.location = "?page=2", .fromHttps = leftOrigin, .fromHttp = leftOrigin},
        {.location = "", .fromHttps = refuse(RefusalReason::EmptyTarget), .fromHttp = refuse(RefusalReason::EmptyTarget)},
        // Private hosts and user information.
        {.location = "http://127.0.0.1/", .fromHttps = privateHost, .fromHttp = privateHost},
        {.location = "https://localhost/", .fromHttps = privateHost, .fromHttp = privateHost},
        {.location = "https://[::1]:8443/", .fromHttps = privateHost, .fromHttp = privateHost},
        {.location = "http://169.254.169.254/latest/meta-data/", .fromHttps = privateHost, .fromHttp = privateHost},
        {.location = "https://2130706433/", .fromHttps = privateHost, .fromHttp = privateHost},
        {.location = "https://user:password@example.org/",
         .fromHttps = refuse(RefusalReason::UserInformation),
         .fromHttp = refuse(RefusalReason::UserInformation)},
        {.location = "https://example.org:99999/",
         .fromHttps = refuse(RefusalReason::MalformedUrl),
         .fromHttp = refuse(RefusalReason::MalformedUrl)},
    };
    for (const auto& item : locations)
    {
        expectCell("redirect from https", fromHttps, named(item.location), both(item.fromHttps), consents);
        expectCell("redirect from http", fromHttp, named(item.location), both(item.fromHttp), consents);
    }

    // The https upgrade of a user's http: URL is an https: request: a redirect back to http: is not followed.
    const auto upgraded = allowedTarget(decideAccess(Origin::user(), named("http://school.example/library.xml"), Purpose::Browse, {}));
    EXPECT_EQ(upgraded.text(), "https://school.example/library.xml");
    expectCell("redirect of the upgrade",
               Origin::redirect(upgraded, AddressClass::Public),
               named("http://school.example/library.xml"),
               both(refuse(RefusalReason::InsecureDowngrade)),
               consentsFor(ConsentKind::PlainHttp, "school.example"));

    // A redirecting target that is not a web target can only come from a mistake; it gets the strictest origin.
    const auto mistaken = Origin::redirect(userTarget("C:/lib/c.xml"), AddressClass::Private);
    EXPECT_EQ(mistaken.kind(), OriginKind::Redirect);
    EXPECT_EQ(mistaken.host(), "");
    expectCell("mistaken", mistaken, named("https://example.org/"), both(ALLOW), consents);
    expectCell("mistaken", mistaken, named("http://example.org/"), both(refuse(RefusalReason::InsecureDowngrade)), consents);
    expectCell("mistaken", mistaken, named("https://localhost/"), both(privateHost), consents);
}

// Bounds.

TEST(LibraryAccessPolicy, LongInputIsRefusedBeforeItIsResolved)
{
    const Columns columns;
    const auto tooLong = both(refuse(RefusalReason::TooLong));
    const std::string longestPath = "C:/" + std::string(limits::MAX_TARGET_BYTES - 3, 'a');
    ASSERT_EQ(longestPath.size(), limits::MAX_TARGET_BYTES);
    EXPECT_EQ(targetText(decideAccess(columns.user, named(longestPath), Purpose::Open, {})), longestPath);
    for (const auto* origin : {&columns.user, &columns.local, &columns.remote, &columns.redirect})
    {
        expectCell("text", *origin, named(longestPath + "a"), tooLong);
        expectCell("base", *origin, named("a.trk", longestPath + "a"), tooLong);
        // Each within the bound, the resolved target beyond it.
        expectCell("resolved", *origin, named("a.trk", longestPath), tooLong);
        expectCell("megabyte", *origin, named(std::string(std::size_t{1} << 20U, '/')), tooLong);
    }

    // The canonical form of a URL is at most three times its length.
    std::string accents = "https://example.org/";
    while (accents.size() + 2 <= limits::MAX_TARGET_BYTES)
    {
        accents += "\xC3\xA9";
    }
    const auto encoded = allowedTarget(decideAccess(columns.user, named(accents), Purpose::Open, {}));
    EXPECT_LE(encoded.text().size(), 3 * limits::MAX_TARGET_BYTES);
    EXPECT_GT(encoded.text().size(), 2 * limits::MAX_TARGET_BYTES);

    // The most "../" steps a reference can hold, over the longest base.
    std::string climb;
    while (climb.size() + 3 < limits::MAX_TARGET_BYTES)
    {
        climb += "../";
    }
    climb += 'x';
    std::string deep = "https://example.org";
    while (deep.size() + 2 <= limits::MAX_TARGET_BYTES)
    {
        deep += "/a";
    }
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(targetText(decideAccess(columns.remote, named(climb, deep), Purpose::Browse, {})).substr(0, 22), "https://example.org/a/");
    // One step more than the base has segments leaves the host.
    EXPECT_EQ(verdict(decideAccess(columns.remote, named(climb, "https://example.org/a"), Purpose::Browse, {})),
              refuse(RefusalReason::LeftOrigin));
    // Generous: the two decisions take well under a millisecond in an optimized build.
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
}

/// A fixed pseudo-random sequence (SplitMix64): the same inputs on every platform and in every run.
class Sequence
{
  public:
    /// The next value below `bound`.
    std::size_t below(std::size_t bound)
    {
        m_State += 0x9E3779B97F4A7C15U;
        auto value = m_State;
        value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9U;
        value = (value ^ (value >> 27U)) * 0x94D049BB133111EBU;
        value ^= value >> 31U;
        return static_cast<std::size_t>(value % bound);
    }

  private:
    std::uint64_t m_State = 301;
};

/// The first check that a decision fails, or "" when it holds every one. These hold whatever the input is.
std::string brokenInvariant(const Origin& origin, const TargetReference& reference, Purpose purpose, const Consents& consents)
{
    const auto decision = decideAccess(origin, reference, purpose, consents);
    if (decision != decideAccess(origin, reference, purpose, consents))
    {
        return "the same arguments gave two decisions";
    }
    const auto* allowed = std::get_if<Allowed>(&decision);
    const auto* confirmation = std::get_if<ConfirmationNeeded>(&decision);
    if (allowed == nullptr && confirmation == nullptr)
    {
        return {};
    }
    const auto target = allowed != nullptr ? allowed->target : confirmation->target.confirmedByUser();
    const auto& text = target.text();
    if (text.empty() || text.size() > 3 * limits::MAX_TARGET_BYTES)
    {
        return "the canonical form is empty or longer than three times the bound";
    }
    if (target.purpose() != purpose)
    {
        return "the target was checked for another purpose";
    }
    if (std::ranges::any_of(text, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F || c == '\\'; }))
    {
        return "a control character or a backslash in " + text;
    }
    // Idempotent: the canonical form decides the same way and is its own canonical form.
    const auto again = decideAccess(origin, {.text = text}, purpose, consents);
    if (targetText(again) != text || again.index() != decision.index())
    {
        return "not its own canonical form: " + text + " became " + verdict(again) + " " + targetText(again);
    }

    const bool fromTheWeb = origin.kind() == OriginKind::RemoteDocument || origin.kind() == OriginKind::Redirect;
    if (target.kind() == TargetKind::Web)
    {
        if (allowed == nullptr)
        {
            return "a web target was confirmed: " + text;
        }
        const auto authority = std::string_view(text).substr(0, text.find('/', text.find("//") + 2));
        if (!(text.starts_with("https://") || text.starts_with("http://")) || target.host().empty() || authority.contains('@') ||
            std::ranges::any_of(target.host(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; }))
        {
            return "not a canonical http(s) URL: " + text;
        }
        // Content from the web reaches a private host only if it came from that host's private address.
        if (fromTheWeb && target.literalHostClass() == AddressClass::Private &&
            (origin.fetchedFrom() != AddressClass::Private || origin.host() != target.host()))
        {
            return "a private host that is not the content's own: " + text;
        }
        if (fromTheWeb && origin.scheme() == WebScheme::Https && target.scheme() != WebScheme::Https)
        {
            return "a downgrade: " + text;
        }
        return {};
    }
    // Paths and shares.
    if ((target.kind() == TargetKind::NetworkShare) != text.starts_with("//"))
    {
        return "a share and a path confused: " + text;
    }
    if (origin.kind() == OriginKind::Redirect)
    {
        return "a redirect led outside the web: " + text;
    }
    if (origin.kind() == OriginKind::RemoteDocument && (confirmation == nullptr || purpose != Purpose::Open))
    {
        return "a remote document's local target was not confirmed: " + text;
    }
    if (target.kind() == TargetKind::NetworkShare && origin.kind() != OriginKind::User && confirmation == nullptr)
    {
        return "a document's share was not confirmed: " + text;
    }
    if (const auto colon = text.rfind(':'); colon != std::string::npos && colon != 1)
    {
        return "a stream name: " + text;
    }
    const auto firstSegment = std::string_view(text).substr(std::min(text.find_first_not_of('/'), text.size()));
    const auto device = firstSegment.substr(0, firstSegment.find('/'));
    if (text.starts_with("//") && (device == "." || device == "?"))
    {
        return "a device namespace: " + text;
    }
    return {};
}

void expectInvariants(const Origin& origin, const TargetReference& reference, Purpose purpose, const Consents& consents)
{
    ASSERT_EQ(brokenInvariant(origin, reference, purpose, consents), "")
        << "\"" << reference.text << "\" against \"" << reference.base << "\"";
}

TEST(LibraryAccessPolicy, NoInputBreaksTheInvariants)
{
    // A start that the parsers recognize, then pieces they treat specially, combined in a fixed pseudo-random order.
    const std::vector<std::string_view> starts = {
        "",
        "",
        "https://",
        "http://",
        "HTTPS://example.org",
        "https://example.org/",
        "http://example.org:",
        "http://localhost",
        "https://127.0.0.1",
        "http://192.168.1.10/",
        "https://[",
        "https://[::1]",
        "https://user@",
        "file:",
        "file:/",
        "file://",
        "file:///",
        "file:///C:/",
        "FILE:////server/",
        "jar:",
        "jar:file:/C:/a.zip!/",
        "jar:https://example.org/a.jar!/",
        "//",
        R"(\\)",
        R"(\\server\share\)",
        R"(\\?\)",
        R"(\\?\C:\)",
        R"(\\?\UNC\)",
        R"(\\.\)",
        "C:/",
        R"(C:\)",
        "/",
        "../",
        "../../../",
        "&",
        "ftp://",
        "data:",
    };
    const std::vector<std::string_view> pieces = {
        "http",
        "https:",
        "file:",
        "jar:",
        ":",
        "/",
        "//",
        "\\",
        "..",
        ".",
        "../",
        "?",
        "#",
        "%",
        "%5C",
        "%2F",
        "%2e",
        "%00",
        "%25",
        "%3A",
        "%zz",
        "@",
        "[",
        "]",
        "::",
        "::1",
        "localhost",
        "127.0.0.1",
        "0x7f.1",
        "0",
        "example.org",
        "printer.local",
        "192.168.1.10",
        "10.1",
        "C:",
        "NUL",
        "COM1",
        "UNC",
        " ",
        "\x01",
        "\xC3\xA9",
        "\xFF",
        "a",
        "x.trk",
        "&",
        "!/",
        "~1",
        "user:pw",
        ":80",
        ":443",
        ":0",
        "1",
        "fe80",
        "ffff",
        "%25eth0",
        "\x7F",
        "\xC2\x85",
        "dir",
        "share",
        "server",
        "=",
        "+",
        "\xE3\x80\x82",
        "x",
    };
    const std::vector<std::string_view> bases = {"",
                                                 "",
                                                 "https://example.org/dir/",
                                                 "http://example.org/dir",
                                                 "http://192.168.1.10/lib/",
                                                 "C:/lib",
                                                 R"(\\server\share\lib)",
                                                 "/home/u/lib",
                                                 "collections",
                                                 "file:///C:/lib/",
                                                 "https://www.compadre.org/osp/services/REST/osp_tracker.cfm?OSPType=Tracker"};
    Consents consents;
    for (const auto* host : {"example.org", "localhost", "127.0.0.1", "192.168.1.10"})
    {
        consents.grant(ConsentKind::PlainHttp, host);
        consents.grant(ConsentKind::PrivateHost, host);
    }
    const std::vector<Origin> origins = {
        Origin::user(),
        Origin::localDocument(),
        Origin::recordedRemoteDocument("https://example.org/dir/c.xml", AddressClass::Public),
        Origin::recordedRemoteDocument("http://example.org/dir/c.xml", AddressClass::Public),
        Origin::recordedRemoteDocument("http://192.168.1.10/lib/c.xml", AddressClass::Private),
        Origin::unrecordedRemoteDocument(),
        Origin::redirect(userTarget("https://example.org/start"), AddressClass::Public),
        Origin::redirect(userTarget("http://example.org/start"), AddressClass::Public),
        Origin::redirect(userTarget("http://192.168.1.10/start"), AddressClass::Private),
    };
    std::array<std::size_t, std::variant_size_v<Decision>> verdicts{};
    Sequence random;
    for (int round = 0; round < 1'500; ++round)
    {
        std::string text(starts[random.below(starts.size())]);
        const auto count = random.below(7);
        for (std::size_t piece = 0; piece < count; ++piece)
        {
            text += pieces[random.below(pieces.size())];
        }
        const auto base = bases[random.below(bases.size())];
        // With every consent in odd rounds, with none in even ones.
        const auto& granted = round % 2 == 1 ? consents : Consents{};
        for (const auto& origin : origins)
        {
            for (const auto purpose : {Purpose::Browse, Purpose::Open})
            {
                ASSERT_NO_FATAL_FAILURE(expectInvariants(origin, {.text = text, .base = base}, purpose, granted)) << "round " << round;
                ++verdicts.at(decideAccess(origin, {.text = text, .base = base}, purpose, granted).index());
            }
        }
    }
    // The inputs reach every kind of decision, not only refusals.
    for (const auto reached : verdicts)
    {
        EXPECT_GT(reached, 20U);
    }
}

TEST(LibraryAccessPolicy, EveryTableTargetIsItsOwnCanonicalForm)
{
    const Columns columns;
    for (const auto& row : tableOfSection4())
    {
        SCOPED_TRACE(row.name);
        for (const auto& target : row.targets)
        {
            for (const auto* origin : {&columns.user, &columns.local, &columns.remote, &columns.redirect})
            {
                for (const auto purpose : {Purpose::Browse, Purpose::Open})
                {
                    expectInvariants(*origin, target, purpose, {});
                }
            }
        }
    }
}

// Limits.

TEST(LibraryAccessLimits, MatchTheDesignsTable)
{
    using namespace std::chrono_literals;
    const std::uint64_t mib = std::uint64_t{1024} * 1024;
    // Collection, library or ComPADRE document: 16 MiB decoded; 50,000 resources.
    EXPECT_EQ(limits::MAX_DOCUMENT_BYTES, 16 * mib);
    EXPECT_EQ(limits::MAX_DOCUMENT_RESOURCES, 50'000U);
    // HTML page: 1 MiB decoded; 64 levels of nesting.
    EXPECT_EQ(limits::MAX_HTML_BYTES, 1 * mib);
    EXPECT_EQ(limits::MAX_HTML_NESTING, 64U);
    // Image or thumbnail: 4 MiB; 4096 x 4096 pixels; 32 images and 16 MiB per page.
    EXPECT_EQ(limits::MAX_IMAGE_BYTES, 4 * mib);
    EXPECT_EQ(limits::MAX_IMAGE_DIMENSION, 4096U);
    EXPECT_EQ(limits::MAX_PAGE_IMAGES, 32U);
    EXPECT_EQ(limits::MAX_PAGE_IMAGE_BYTES, 16 * mib);
    // Archive download: 544 MiB, 4096 members and 512 MiB expanded, the workspace's values.
    EXPECT_EQ(limits::MAX_ARCHIVE_BYTES, 544 * mib);
    EXPECT_EQ(limits::MAX_ARCHIVE_MEMBERS, 4096U);
    EXPECT_EQ(limits::MAX_ARCHIVE_EXPANDED_BYTES, 512 * mib);
    EXPECT_EQ(limits::MAX_ARCHIVE_BYTES, static_cast<std::uint64_t>(motrack::MAX_TRACKER_ARCHIVE_BYTES));
    EXPECT_EQ(limits::MAX_ARCHIVE_EXPANDED_BYTES, static_cast<std::uint64_t>(motrack::MAX_TRACKER_EXTRACTED_BYTES));
    // Other media download: 2 GiB; confirmation above 256 MiB or when the size is unknown.
    EXPECT_EQ(limits::MAX_MEDIA_BYTES, 2048 * mib);
    EXPECT_EQ(limits::MEDIA_CONFIRMATION_BYTES, 256 * mib);
    // Redirects: 5.
    EXPECT_EQ(limits::MAX_REDIRECTS, 5U);
    // Sub-libraries and imports: depth 8 and 256 documents.
    EXPECT_EQ(limits::MAX_LIBRARY_DEPTH, 8U);
    EXPECT_EQ(limits::MAX_LIBRARY_DOCUMENTS, 256U);
    // Connections: 4, at most 2 per host.
    EXPECT_EQ(limits::MAX_CONNECTIONS, 4U);
    EXPECT_EQ(limits::MAX_CONNECTIONS_PER_HOST, 2U);
    // Time: 15 s to connect; 30 s without a byte.
    EXPECT_EQ(limits::CONNECT_TIMEOUT, 15s);
    EXPECT_EQ(limits::IDLE_TIMEOUT, 30s);
    // Folder scan for a live collection: depth 16; 20,000 entries.
    EXPECT_EQ(limits::MAX_SCAN_DEPTH, 16U);
    EXPECT_EQ(limits::MAX_SCAN_ENTRIES, 20'000U);
    // Search: 5,000 results shown.
    EXPECT_EQ(limits::MAX_SEARCH_RESULTS_SHOWN, 5'000U);
    // The policy's own bounds.
    EXPECT_EQ(limits::MAX_TARGET_BYTES, 8192U);
    EXPECT_EQ(limits::MAX_HOST_BYTES, 253U);
    EXPECT_EQ(limits::MAX_HOST_LABEL_BYTES, 63U);
}

} // namespace
