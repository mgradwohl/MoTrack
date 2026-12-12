#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

/// The Library Browser's access policy (slice I6.1): the rule that decides what a collection, a library file, a
/// page or a redirect may make MoTrack fetch or open. docs/library-browser.md, section 4, is the specification;
/// its table is reproduced cell by cell in tests/library_access_policy_test.cpp.
///
/// The policy is text in, decision out. It reads no file, resolves no name and opens no connection, so the answer
/// is the same on every platform and nothing is touched before it is given: merely testing whether
/// `\\server\share\x` exists would start an SMB session.
///
/// **Origin.** Every target is judged with the origin of the content that named it (`Origin`): a string of the
/// user's own, a local document, a document fetched over http(s), or a redirecting response. Content keeps its
/// origin wherever its bytes later live; a remote document read from the cache is still remote.
///
/// **Decided here, at classification time:** the canonical form of the target, its class (a row of the table),
/// whether its host is private *by its spelling* (address literals in every notation, `localhost`, `*.localhost`,
/// `*.local`), and the cell of the table for the origin and purpose.
///
/// **Decided at fetch time, by a later slice, and only an input here:** the class of the address a document or
/// a redirecting response actually came from (`AddressClass`, given to `Origin::remoteDocument` and
/// `Origin::redirect`). A public name that resolves to a private address is found by the transport (I6.5b), which
/// resolves names itself; this file never does. Until then callers take the class from
/// `CheckedTarget::literalHostClass`. Whether a local target is a regular file rather than a FIFO, socket or
/// device is checked on the open handle by the file layer; the policy refuses the *names* of devices.
///
/// **Canonical form, computed before classification and never changed after it.** `decideAccess` resolves the
/// reference against its base with L1's `resolvePathChecked` (OSP's rule, on the text as written), and then:
/// replaces backslashes by slashes; unwraps one `jar:`; percent-decodes a `file:` URL into the path it names
/// (`file://host/x` is the share `//host/x`, `file:///C:/x` is `C:/x`); removes one Windows `\\?\` or `\\?\UNC\`
/// prefix; lower-cases the scheme and host of an http(s) URL, writes an IPv4 host in dotted decimal and an IPv6
/// host in RFC 5952 form, drops the default port and the fragment, and percent-encodes the bytes a URL may not
/// hold. L1's `classifyPath` classifies the result. `CheckedTarget::text` is that string. **Open or fetch
/// `CheckedTarget::location`, never `text`.** The location is that string or its archive part, and the transport
/// and the file layer use it as it is: no decoding, separator conversion, prefix removal, trimming or splitting
/// afterwards.
/// A `%5C` in a plain path or an http(s) URL is therefore never a backslash, and `%255C` in a `file:` URL is the
/// three characters `%5C` of a file name.
///
/// **Host names** must be ASCII. This library has no Unicode tables, so an internationalized name is refused
/// (`RefusalReason::HostNotAscii`) until the service has converted it to its ASCII (punycode) form.
///
/// **Archive members.** As in L1 and OSP, the first "!/" of a target ends the name of an archive and starts the
/// name of a member, whatever those names are. The canonical form is split there once, by L1's
/// `splitArchiveMember`, and three things are checked: the whole target; the archive part, by every rule for a
/// target of its own, which must also name a file and be the same kind of target in the same place as the whole;
/// and the member's name, percent-decoded once for a URL, by the archive reader's rules for safe names
/// (docs/native-format.md) except their length limit. A member's name cannot hold a second "!/".
///
/// **References.** What a document names is judged together with the base path it belongs to, before L1 resolves
/// it (`TargetReference`). A resolved path no longer shows its base, so the results of `resolvedPath`,
/// `resolvePathChecked`, `absoluteTarget`, `absoluteHtmlPath`, `browserAbsoluteTarget` and `browserHtmlPath` must
/// not be passed on their own. `TargetReference::targetOf` and `htmlPathOf` make the reference of a resource, also
/// for a collection that has children, whose target is appended to its base path without a separator. A reference
/// that a document from the web makes without a base is refused.
///
/// **Place.** A reference that is joined to its base stays in the place the base lives in: the same scheme, host
/// and port, the same server, the same drive, the current directory of the same drive, the root, or no place for
/// paths that are not absolute. A base inside an archive also keeps it in that archive. The base is read as a
/// directory, and both are compared in canonical form, so it does not matter how the base is written.
///
/// **Bounds.** A reference, base, resolved target or canonical form longer than `limits::MAX_TARGET_BYTES` is
/// refused, the first two before anything is resolved. Below that bound the work is linear in the input, except
/// L1's resolution of leading `../` steps, which is at most (bytes / 3) steps over the base; memory is at most a few
/// copies of the input (the canonical form of a URL is built before it is measured, at most three times as long as
/// the resolved target). Nothing recurses, and nothing throws except when an allocation fails.
namespace motrack::library
{

struct Resource;

/// Who named a target (the columns of the table).
enum class OriginKind : std::uint8_t
{
    /// The exact string the user typed, chose in a file dialog or dropped, the same string returning from Open
    /// recent or a restored tab, and the built-in addresses. Nothing computed from fetched content is a user string.
    User,
    /// A file read from the local file system, or a node pasted from the clipboard into a local collection. It may
    /// have been written by an attacker.
    LocalDocument,
    /// Anything fetched over http(s), also when read from the cache or a download later.
    RemoteDocument,
    /// The `Location` of a response, judged as content of the redirecting URL.
    Redirect,
};

/// The class of an address: of the one a document was fetched from (recorded by the caller at fetch time), or of
/// a host as it is spelled.
enum class AddressClass : std::uint8_t
{
    Public,
    /// Loopback, link-local and private-use addresses, and the names that mean them.
    Private,
};

enum class WebScheme : std::uint8_t
{
    Https,
    Http,
};

/// Why a target is wanted.
enum class Purpose : std::uint8_t
{
    Browse, ///< Automatic: collection documents, pages, images, thumbnails.
    Open,   ///< The user asked for this target.
};

/// What a checked target is, after canonicalization.
enum class TargetKind : std::uint8_t
{
    Web,          ///< An http: or https: URL, possibly with an archive member ("a.trz!/b.html").
    LocalPath,    ///< A relative or absolute path of the local file system, possibly with an archive member.
    NetworkShare, ///< "//server/share/...": a UNC path or a `file://host/...` URL.
};

/// A target the policy allowed, in its canonical form. Only `decideAccess` (and a `PendingTarget` the user
/// confirmed) makes one, so code that takes a `CheckedTarget` cannot be handed an unchecked string.
class CheckedTarget
{
  public:
    /// The whole canonical target, only to show, record and decide again. Never open or fetch it: use `location`.
    [[nodiscard]] const std::string& text() const noexcept
    {
        return m_Text;
    }
    /// What to open or fetch, as it is: the archive when the target names a member of one, otherwise the whole target.
    [[nodiscard]] const std::string& location() const noexcept
    {
        return m_ArchivePath.empty() ? m_Text : m_ArchivePath;
    }
    /// The archive and the member's name when the target names a member of an archive, otherwise both empty. Both
    /// were checked, so `text` is never split again. The name only selects a member; it is never used as a path.
    [[nodiscard]] const std::string& archivePath() const noexcept
    {
        return m_ArchivePath;
    }
    [[nodiscard]] const std::string& memberPath() const noexcept
    {
        return m_MemberPath;
    }
    [[nodiscard]] TargetKind kind() const noexcept
    {
        return m_Kind;
    }
    /// The purpose it was checked for. A target checked for `Open` was not checked for automatic use.
    [[nodiscard]] Purpose purpose() const noexcept
    {
        return m_Purpose;
    }
    /// Web targets only.
    [[nodiscard]] std::optional<WebScheme> scheme() const noexcept
    {
        return m_Scheme;
    }
    /// Web targets only, otherwise empty: the lower-case ASCII host without the port, an IPv6 address in brackets.
    [[nodiscard]] const std::string& host() const noexcept
    {
        return m_Host;
    }
    /// Web targets only: the port to connect to, the URL's own or its scheme's default.
    [[nodiscard]] std::optional<std::uint16_t> port() const noexcept
    {
        return m_Port;
    }
    /// Web targets only: the class the host's spelling gives. `Public` says nothing about the address a name
    /// resolves to.
    [[nodiscard]] std::optional<AddressClass> literalHostClass() const noexcept
    {
        return m_HostClass;
    }
    /// The number of redirects that led to this target: 0 unless it was allowed for an `Origin::redirect`.
    [[nodiscard]] unsigned redirectsFollowed() const noexcept
    {
        return m_Redirects;
    }

    friend bool operator==(const CheckedTarget&, const CheckedTarget&) = default;

  private:
    friend struct TargetFactory; // Defined in access_policy.cpp only.
    CheckedTarget() = default;

    std::string m_Text;
    std::string m_ArchivePath;
    std::string m_MemberPath;
    TargetKind m_Kind = TargetKind::LocalPath;
    Purpose m_Purpose = Purpose::Browse;
    std::optional<WebScheme> m_Scheme;
    std::string m_Host;
    std::optional<std::uint16_t> m_Port;
    std::optional<AddressClass> m_HostClass;
    unsigned m_Redirects = 0;
};

/// A target that may be used only after the user confirmed it.
class PendingTarget
{
  public:
    /// The canonical target, to show in the question.
    [[nodiscard]] const std::string& text() const noexcept
    {
        return m_Target.text();
    }
    [[nodiscard]] TargetKind kind() const noexcept
    {
        return m_Target.kind();
    }
    /// The checked target. Call it only after the user accepted the confirmation this target came with; the
    /// confirmation is for this target and this request, and is not remembered.
    [[nodiscard]] CheckedTarget confirmedByUser() const
    {
        return m_Target;
    }

    friend bool operator==(const PendingTarget&, const PendingTarget&) = default;

  private:
    friend struct TargetFactory;
    explicit PendingTarget(CheckedTarget target) : m_Target(std::move(target))
    {}

    CheckedTarget m_Target;
};

/// The origin of the content that names a target: its kind and, for content from the web, the scheme and host of
/// the document's (or the redirecting response's) URL and the class of the address it was fetched from.
class Origin
{
  public:
    [[nodiscard]] static Origin user();
    [[nodiscard]] static Origin localDocument();
    /// A document fetched with `fetched` (the final URL, after redirects) from an address of class `fetchedFrom`.
    /// A `fetched` that is not a web target gives `unrecordedRemoteDocument()`.
    [[nodiscard]] static Origin remoteDocument(const CheckedTarget& fetched, AddressClass fetchedFrom);
    /// The same from a stored record: the document's URL as text and the class recorded when it was fetched. A
    /// URL the policy cannot read as an http(s) URL gives `unrecordedRemoteDocument()`.
    [[nodiscard]] static Origin recordedRemoteDocument(std::string_view documentUrl, AddressClass fetchedFrom);
    /// The strictest origin, for an entry without a record: a remote document with no host of its own, fetched
    /// over https from a public address. It can reach no private host and never uses plain http.
    [[nodiscard]] static Origin unrecordedRemoteDocument();
    /// The `Location` of the response to `redirecting`, which came from an address of class `fetchedFrom`. The
    /// redirect count continues from `redirecting`, so a chain cannot lose count of itself.
    [[nodiscard]] static Origin redirect(const CheckedTarget& redirecting, AddressClass fetchedFrom);

    [[nodiscard]] OriginKind kind() const noexcept
    {
        return m_Kind;
    }
    /// Remote documents and redirects: the scheme of the naming URL.
    [[nodiscard]] std::optional<WebScheme> scheme() const noexcept
    {
        return m_Scheme;
    }
    /// Remote documents and redirects: the host of the naming URL; empty for an unrecorded one.
    [[nodiscard]] const std::string& host() const noexcept
    {
        return m_Host;
    }
    /// Remote documents and redirects: the class of the address the content was fetched from.
    [[nodiscard]] std::optional<AddressClass> fetchedFrom() const noexcept
    {
        return m_FetchedFrom;
    }
    /// Redirects: how many redirects were followed to reach the redirecting URL.
    [[nodiscard]] unsigned redirectsFollowed() const noexcept
    {
        return m_Redirects;
    }

    friend bool operator==(const Origin&, const Origin&) = default;

  private:
    Origin() = default;

    OriginKind m_Kind = OriginKind::RemoteDocument;
    std::optional<WebScheme> m_Scheme;
    std::string m_Host;
    std::optional<AddressClass> m_FetchedFrom;
    unsigned m_Redirects = 0;
};

/// What the user can consent to for a host. The two are separate questions: one consent never implies the other.
enum class ConsentKind : std::uint8_t
{
    PlainHttp,   ///< Unencrypted http: to a public host.
    PrivateHost, ///< A local document reaching a host of the user's own machine or network.
};

/// The per-host consents in effect, kept by the caller (the application's settings) and given to each decision.
/// Hosts are compared as `CheckedTarget::host` spells them.
class Consents
{
  public:
    void grant(ConsentKind kind, std::string_view host);
    void revoke(ConsentKind kind, std::string_view host);
    [[nodiscard]] bool has(ConsentKind kind, std::string_view host) const;

  private:
    std::vector<std::pair<ConsentKind, std::string>> m_Granted;
};

/// A target as something names it: complete text, or the text and base path of a document. The text is exactly as
/// written: not trimmed, decoded or resolved. Never make one from a path that L1 has already resolved (see
/// "References" above).
class TargetReference
{
  public:
    /// How the base and the text become one target.
    enum class Join : std::uint8_t
    {
        Complete, ///< The text is the target; there is no base.
        Resolve,  ///< L1's `resolvedPath`.
        Append,   ///< The base and then the text, without a separator: a collection that has children.
    };

    /// The exact string the user typed, chose or dropped, also when it returns from Open recent or a restored tab.
    [[nodiscard]] static TargetReference userString(std::string text);
    /// The `Location` of a response, after the transport resolved it against the redirecting URL (RFC 3986).
    [[nodiscard]] static TargetReference redirectLocation(std::string text);
    /// The `CheckedTarget::text` of an earlier decision, when it returns from a record.
    [[nodiscard]] static TargetReference checkedText(std::string text);
    /// Anything else that a document names, and the base path it is resolved against. Only a local document can
    /// have an empty base.
    [[nodiscard]] static TargetReference inDocument(std::string text, std::string base);
    /// The target and the HTML page of the last resource of `lineage` in the collection at `documentPath`, joined
    /// to their base as `browserAbsoluteTarget` and `browserHtmlPath` join them; none when the resource has none.
    /// `documentPath` is where the collection came from, its final URL if it was fetched, not where a copy of it is.
    [[nodiscard]] static std::optional<TargetReference> targetOf(std::span<const Resource* const> lineage, std::string_view documentPath);
    [[nodiscard]] static std::optional<TargetReference> htmlPathOf(std::span<const Resource* const> lineage, std::string_view documentPath);

    [[nodiscard]] const std::string& text() const noexcept
    {
        return m_Text;
    }
    [[nodiscard]] const std::string& base() const noexcept
    {
        return m_Base;
    }
    [[nodiscard]] Join join() const noexcept
    {
        return m_Join;
    }

  private:
    TargetReference(std::string text, std::string base, Join join);

    std::string m_Text;
    std::string m_Base;
    Join m_Join = Join::Complete;
};

/// What an https upgrade leaves to do when it fails.
enum class PlainHttpFallback : std::uint8_t
{
    /// The target is the reference as written (in canonical form).
    NotApplicable,
    /// The target is the https: form of an http: URL. If it cannot be fetched, plain http: needs the user's
    /// `ConsentKind::PlainHttp` for the target's host; grant it and decide again.
    AfterConsent,
    /// The target is the https: form of an http: URL, and plain http: is refused: the document came over https:.
    Never,
};

struct Allowed
{
    CheckedTarget target;
    PlainHttpFallback plainHttp = PlainHttpFallback::NotApplicable;

    friend bool operator==(const Allowed&, const Allowed&) = default;
};

/// The target needs a per-host consent that is not in `Consents`. Ask, grant it and decide again.
struct ConsentNeeded
{
    ConsentKind kind = ConsentKind::PlainHttp;
    std::string host;

    friend bool operator==(const ConsentNeeded&, const ConsentNeeded&) = default;
};

enum class ConfirmReason : std::uint8_t
{
    LocalPathFromRemoteDocument, ///< A document from the web names a file of this computer.
    ShareFromLocalDocument,      ///< A local document names a network share.
    ShareFromRemoteDocument,     ///< A document from the web names a network share.
};

/// The choice a confirmation offers when the user just presses Enter.
enum class ConfirmDefault : std::uint8_t
{
    Unspecified, ///< The design names no default.
    Cancel,
};

/// The target needs the user's confirmation for this one use; the question shows `target.text()`.
struct ConfirmationNeeded
{
    ConfirmReason reason = ConfirmReason::LocalPathFromRemoteDocument;
    ConfirmDefault defaultChoice = ConfirmDefault::Unspecified;
    PendingTarget target;

    friend bool operator==(const ConfirmationNeeded&, const ConfirmationNeeded&) = default;
};

/// Why a target is refused. The interface translates the code; the model holds no message text. When several
/// apply, the first in this order is reported, except that a redirect's hop limit comes before everything.
enum class RefusalReason : std::uint8_t
{
    TooLong,     ///< The reference, its base, the resolved target or its canonical form exceeds `limits::MAX_TARGET_BYTES`.
    InvalidText, ///< Not UTF-8, or a control character (NUL, C0, DEL, C1), also after decoding a `file:` URL.
    EmptyTarget, ///< Nothing is named. An empty reference does not name its base.
    /// Any scheme other than http:, https:, file: and one jar: (ftp:, smb:, qrc:, data:, mailto:, javascript:,
    /// custom schemes).
    UnsupportedScheme,
    UserInformation, ///< `user:password@` in a URL. For a user string, the interface asks to remove it.
    /// An http(s), file: or jar: URL that does not parse strictly: no `//host`, a bad port, a host that is not a
    /// name or an address, a bad percent escape, a query on a file: URL.
    MalformedUrl,
    HostNotAscii, ///< An internationalized host name that was not converted to ASCII before the decision.
    /// `\\.\` and `\\?\` device paths, `\??\`, and reserved device names (CON, NUL, COM1, ...) in any segment, also
    /// of the archive part and the member's name.
    DevicePath,
    /// A ':' anywhere but in a drive prefix: a Windows alternate data stream such as `x.exe:y.html`.
    ColonInPath,
    /// The part of the target before its first "!/" does not name a file, or is another kind of target or lives in
    /// another place than the whole; or the part after it is not a safe name for a member.
    ArchiveMember,
    /// The target left its origin: joined to its base, it is not in the base's place or archive; content from the
    /// web names a path that is not absolute; or a document from the web names something without a base.
    LeftOrigin,
    LocalTargetNotBrowsed,  ///< A document from the web names a local path, and nobody asked to open it.
    ShareNotBrowsed,        ///< A document names a network share, and nobody asked to open it.
    PrivateHost,            ///< A document from the web or a redirect names a private host that is not its own.
    InsecureDowngrade,      ///< Plain http: named by content that came over https:.
    RedirectNotWeb,         ///< A redirect to anything but an http(s) URL.
    RedirectWithoutConsent, ///< A redirect to plain http: on a host without the user's consent.
    TooManyRedirects,       ///< More than `limits::MAX_REDIRECTS`.
};

struct Refused
{
    RefusalReason reason = RefusalReason::EmptyTarget;

    friend bool operator==(const Refused&, const Refused&) = default;
};

/// The closed result of a decision: use the target, ask for a per-host consent, ask for a per-target
/// confirmation, or refuse.
using Decision = std::variant<Allowed, ConsentNeeded, ConfirmationNeeded, Refused>;

/// Whether Windows reads a name, or the part of it before its first '.' or ':', as a device: CON, PRN, AUX, NUL,
/// CONIN$, CONOUT$, COM0-COM9 and LPT0-LPT9 (also with the superscript digits 1-3), in any case and followed by
/// spaces. Spaces before the name do not make it a device's. The list is the workspace's archive rule.
[[nodiscard]] bool isWindowsDeviceName(std::string_view name);

/// Decides whether content of `origin` may make MoTrack use `reference` for `purpose`, given the per-host
/// `consents` in effect. Pure: the same arguments give the same decision, and nothing outside them is read.
/// Deciding again on an allowed target's `text()` gives the same target.
[[nodiscard]] Decision decideAccess(const Origin& origin, const TargetReference& reference, Purpose purpose, const Consents& consents);

/// The class of an IP address as Qt writes one ("192.168.1.2", "::1", "fe80::1%eth0"), by the same list as a host's
/// spelling; none when `address` is not an address.
[[nodiscard]] std::optional<AddressClass> addressClass(std::string_view address);

/// Whether content of `origin` may connect to an address of class `resolved` that the host of `target`, a web target
/// it was allowed, resolved to (§4 "Private hosts", slice I6.5b). A public address is allowed, and so is any address
/// of a host that is private as spelled, which `decideAccess` judged already. A private address of a name that is
/// public as spelled is judged by the row "Private host": allowed for the user, after the user's consent for the host
/// for a local document, and for a remote document or a redirect only when that content itself came from a private
/// address and names its own host. Gives `Allowed` with `target` itself, `ConsentNeeded` or `Refused`.
[[nodiscard]] Decision
decideResolvedAddress(const Origin& origin, const CheckedTarget& target, AddressClass resolved, const Consents& consents);

} // namespace motrack::library
