# mod_siprec

A FreeSWITCH module that implements [RFC 7866][rfc7866] SIPREC
(Session Recording Protocol) as a Session Recording Client (SRC),
with [RFC 7865][rfc7865]-compliant metadata.

For each call you want to record, mod_siprec opens a parallel
SIP INVITE ([RFC 3261][rfc3261]) to a configured Session
Recording Server (SRS), attaches a `multipart/mixed`
([RFC 2046][rfc2046]) body containing both the [SDP][rfc4566]
offer and an XML metadata document, taps the original call's
audio via a FreeSWITCH media bug, and forks the captured audio
as [RFC 3550][rfc3550] RTP to the endpoints negotiated in the
SRS's 200 OK answer.

[rfc2046]: https://datatracker.ietf.org/doc/html/rfc2046
[rfc3261]: https://datatracker.ietf.org/doc/html/rfc3261
[rfc3550]: https://datatracker.ietf.org/doc/html/rfc3550
[rfc3551]: https://datatracker.ietf.org/doc/html/rfc3551
[rfc3711]: https://datatracker.ietf.org/doc/html/rfc3711
[rfc4566]: https://datatracker.ietf.org/doc/html/rfc4566
[rfc4568]: https://datatracker.ietf.org/doc/html/rfc4568
[rfc5888]: https://datatracker.ietf.org/doc/html/rfc5888
[rfc7865]: https://datatracker.ietf.org/doc/html/rfc7865
[rfc7866]: https://datatracker.ietf.org/doc/html/rfc7866

## Status

All paths build and lint clean. The unit suite for the
FreeSWITCH-free units (SDP-answer parser, metadata builder, G.711
tables, string builder, URI check) passes 161/161 assertions at 100%
line coverage of those units; the allocator-failure and 64 MB-cap
paths are exercised via a realloc fault-injection seam and over-cap
inputs. Those units are about a fifth of the non-test code. The four
FreeSWITCH-dependent files are compile-checked with `-Werror` against
FreeSWITCH's headers (`make -f Makefile.test fscheck`) but have no
automated behavioural test. The module also links
and loads in a real FreeSWITCH built from source — the
[`tests/load/`](tests/load/) Docker gate boots FS and confirms
`module_exists mod_siprec` with all four apps registered. The dispatch / media / signalling pipeline has been
audited and the broken pieces from the original fork have been
replaced. Live integration against siprec-receiver is documented in
[`tests/README.md`](tests/README.md) as the operator
verification path. Note that v1.6.0–v1.6.1 changed what goes on the
wire (a `a=sendonly` offer, `a=label:1` in the first INVITE, re-INVITEs
that reach the SRS, and RFC 7865 §6.9 metadata IDs), so re-validate
against a live SRS (e.g. [TransNexus ClearIP][clearip]) before
upgrading.

[clearip]: https://transnexus.com/clearip/

| Concept | Spec | Status |
|---|---|---|
| SRC INVITE with `Require: siprec` | [RFC 7866 §6.1][rfc7866-6.1] | ✅ via `switch_ivr_originate` ovars |
| `+sip.src` Contact feature tag | [RFC 7866 §5.2.1][rfc7866-5.2.1] | ✅ via `sip_invite_contact_params=~+sip.src` ovar; the leading `~` tells `sofia_overcome_sip_uri_weakness` (sofia_glue.c:854,891) to place the tag AFTER the closing `>`, yielding `Contact: <sip:src@host:port>;+sip.src` per the spec |
| `multipart/mixed` (SDP + metadata) | [RFC 7866 §6.1.2][rfc7866-6.1.2] / [RFC 2046][rfc2046] | ✅ `sip_multipart` channel var |
| BYE on hangup | [RFC 7866 §6.4][rfc7866-6.4] | ✅ `on_hangup` state handler (`on_destroy` as backstop) |
| Recording leg media timeout | — | ✅ disabled on the recording leg (`media_timeout=0`, `rtp_timeout_sec=0`): the SRS sends no RTP back, so a profile's `rtp-timeout-sec` would otherwise hang the leg up mid-recording |
| Module unload / hot-swap mid-call | — | ✅ `unload mod_siprec` waits for any in-flight `siprec`/`siprec_pause`/`siprec_resume`/`siprec_stop` invocation to finish (an op barrier: entries begun after shutdown starts refuse instead of racing it), BYEs every recording and unbinds every hangup handler the module put on a channel (a call's once its last recording stops; a recording leg's before the module BYEs it), so no channel — and no returning app thread — calls into the unmapped `.so` afterwards |
| SRS-initiated BYE | [RFC 3261 §15][rfc3261] | ✅ the recording leg's own hangup handler stops the RTP fork at once; a later `siprec` under the same handle replaces the dead recording |
| pause / resume re-INVITE | [RFC 7866 §6.4][rfc7866-6.4] | ✅ `siprec_pause` / `siprec_resume` apps; re-INVITE offers `a=inactive` / `a=sendonly` via `origination_audio_mode` + `MEDIA_RENEG` (mod_sofia regenerates the SDP, so ports and codecs stay as negotiated). **PCI-safe**: pause sets the recording bug's native `SMBF_PAUSE` (FreeSWITCH stops capturing audio at the io pump — no frames forked, nothing buffered to burst on resume) *before* sending `a=inactive`, so cardholder audio never leaves the box |
| explicit stop | [RFC 7866 §6.4][rfc7866-6.4] | ✅ `siprec_stop` app — detaches the media fork + BYEs the SRS leg mid-call; no-arg form stops every recording on the leg (PCI-safe default). Not resumable; start a fresh `siprec` to record again |
| sendonly direction on SRC streams | [RFC 7866 §7.4][rfc7866-7.4] | ✅ `origination_audio_mode=sendonly` on the recording leg (mod_sofia's default offer is `sendrecv`) |
| `a=label:N` per stream | [RFC 7866 §8.5][rfc7866-8.5] | ✅ `a=label:1` (and `a=label:2` in separate-streams mode) in the initial offer via the `rtp_append_audio_sdp` ovar (mod_sofia appends it inside the audio `m=` block of every offer it generates, so pause/resume re-INVITEs keep it) |
| Single mixed-audio stream (both directions) | [RFC 7866 §7][rfc7866-7] | ✅ default: one `m=audio` block in the offer, one `<stream>` in metadata. The audio bug observes both directions (`SMBF_READ_STREAM \| SMBF_WRITE_STREAM`); `switch_core_media_bug_read` returns them already mixed, so the single forked stream carries **both** parties. Drained on a fixed `SMBF_READ_PING` tick, the same way `session_record` clocks its mixed capture |
| Separate RX / TX streams | [RFC 7866 §7][rfc7866-7] / [§8.5][rfc7866-8.5] | ✅ opt-in `separate-streams`: the offer carries two labelled `m=audio` sections (label 1 = audio the recorded leg receives, label 2 = audio it sends), the metadata two `<stream>`s attributed to the right participants, and the fork two RTP streams (own SSRC and sequence, one clock) from a stereo media bug. mod_sofia can't emit a second `m=` line itself, so the module appends it through `rtp_append_audio_sdp`; if the SRS declines either stream, or the leg is multichannel, the call falls back to one mixed stream with a logged warning (the already-sent metadata still names two streams) |
| DTMF tone forking | [RFC 7866 §8.4][rfc7866-8.4] | ✅ passes through the audio bug |
| communication-failure soft-fail | [RFC 7866 §11.1.1][rfc7866-11.1.1] | ✅ original call unaffected on dispatch failure |
| SRS failover (multiple endpoints, ordered) | [RFC 7866 §11.1.1][rfc7866-11.1.1] | ✅ multiple `<recording-server>` entries, walked in config order |
| Per-call (ad-hoc) SRS endpoint | [RFC 7866 §6.1][rfc7866-6.1] | ✅ pass a SIP URI as a second `siprec` arg (`siprec <handle> sip:host:port;transport=tls`) to record to an SRS chosen per call, with no `siprec.conf` entry. The handle remains the key for `siprec_pause`/`resume`/`stop` |
| Fail-closed when no SRS resolves | — | ✅ `src-enabled="false"` makes `siprec` a logged no-op (no INVITE, no RTP fork); an unresolved handle with no ad-hoc URI warns and records nothing — the call proceeds, no audio is transmitted |
| SRTP for the recording RTP fork | [RFC 7866 §11.2][rfc7866-11.2] / [RFC 3711][rfc3711] / [RFC 4568][rfc4568] | ❌ not supported. SDES keymat must travel in the initial offer (RFC 4568 §5.1) and our offer is sofia auto-gen which doesn't carry `a=crypto`. The clean path needs the same offer-time SDP-override hook the multi-track work needs. SRSes that require SRTP will reject our `RTP/AVP` offer with `488 Not Acceptable Here`; failover or pin a strict-SRTP-not-required SRS. |
| SIPS transport for SRC→SRS | [RFC 7866 §11.3][rfc7866-11.3] | ✅ `transport=tls` config |
| SDP offer + `a=label:N` cross-reference | [RFC 4566][rfc4566] / [RFC 7866 §7][rfc7866-7] / [RFC 7866 §8.5][rfc7866-8.5] | ✅ mod_sofia auto-generates the single-`m=audio` offer; `a=label:1` matches the metadata's `<stream><label>1</label>` |
| Pause/resume `o=` version bump | [RFC 4566 §5.2][rfc4566] | ✅ mod_sofia bumps session-version on every regenerated offer |
| RTP packet framing (V=2, M-bit at talkspurt start, big-endian seq/ts/SSRC) | [RFC 3550 §5.1][rfc3550] / [RFC 3551 §4.1][rfc3551] | ✅ `siprec_media.c` |
| IPv4 and IPv6 RTP fork | [RFC 4566 §5.7][rfc4566] | ✅ `c=IN IP4` / `c=IN IP6` answer endpoints are both parsed (`siprec_sdp_addr_kind`) and the fork opens the matching socket family. The live test's `ipv6` scenario verifies RTP delivery to `::1` |
| Random SSRC | [RFC 3550 §8.1][rfc3550] | ✅ /dev/urandom seed |
| G.711 µ-law / A-law encoders | [G.711][g711] | ✅ branch-free lookup tables (`siprec_g711.c`), INT16_MIN-safe, bit-verified vs reference for all 65536 inputs. Wideband / multichannel legs are downmixed and resampled to 8 kHz first |
| `<recording>` schema (top-level element + sequence) | [RFC 7865 §5 / Appendix A][rfc7865] | ✅ |
| `<datamode>` (`complete` + `partial`) | [RFC 7865 §5.1][rfc7865] | ✅ |
| `<group>` (`group_id`, `<associate-time>`) | [RFC 7865 Appendix A][rfc7865] | ✅ |
| `<session>` (`session_id`, `<reason>`, `<group-ref>`, `<start-time>`) | [RFC 7865 Appendix A][rfc7865] | ✅ |
| `<participant>` (`participant_id`, `<nameID>`) | [RFC 7865 Appendix A][rfc7865] | ✅ schema-strict (no inline send/recv, no session_id attr) |
| Participant AORs (`<nameID aor>`) | [RFC 7865 Appendix A][rfc7865] | ✅ normalized to URIs: `user@host` gets `sip:`, bare numbers become `sip:<n>@<host>` |
| Metadata IDs (`*_id`, `<group-ref>`, `<send>`) | [RFC 7865 §6.9][rfc7865] | ✅ standard base64 of 16 identity bytes (`xs:base64Binary`); `session_id` preserves the channel UUID or `CA` + 32-hex CallSid identity. Arbitrary non-UUID channel names use a fresh UUID logged alongside the channel name; other metadata IDs are fresh |
| `<stream>` (`stream_id`, `session_id`, `<label>`) | [RFC 7865 Appendix A][rfc7865] | ✅ |
| `<participantsessionassoc>` / `<participantstreamassoc>` | [RFC 7865 Appendix A][rfc7865] | ✅ |
| XML escaping for caller-supplied content | [RFC 7865 §5][rfc7865] | ✅ &amp; &lt; &gt; &quot; &apos; |

[rfc7866-5.2.1]: https://datatracker.ietf.org/doc/html/rfc7866#section-5.2.1
[rfc7866-6.1]: https://datatracker.ietf.org/doc/html/rfc7866#section-6.1
[rfc7866-6.1.2]: https://datatracker.ietf.org/doc/html/rfc7866#section-6.1.2
[rfc7866-6.4]: https://datatracker.ietf.org/doc/html/rfc7866#section-6.4
[rfc7866-7]: https://datatracker.ietf.org/doc/html/rfc7866#section-7
[rfc7866-7.4]: https://datatracker.ietf.org/doc/html/rfc7866#section-7.4
[rfc7866-8.4]: https://datatracker.ietf.org/doc/html/rfc7866#section-8.4
[rfc7866-8.5]: https://datatracker.ietf.org/doc/html/rfc7866#section-8.5
[rfc7866-11.1.1]: https://datatracker.ietf.org/doc/html/rfc7866#section-11.1.1
[rfc7866-11.2]: https://datatracker.ietf.org/doc/html/rfc7866#section-11.2
[rfc7866-11.3]: https://datatracker.ietf.org/doc/html/rfc7866#section-11.3
[g711]: https://www.itu.int/rec/T-REC-G.711

## Build

mod_siprec uses FreeSWITCH's in-tree autotools build. Stage the
sources alongside your FS source tree, register the module in
`build/modules.conf.in`, and bootstrap:

```sh
ln -sf $PWD src/mod/applications/mod_siprec
echo 'applications/mod_siprec' >> build/modules.conf.in
./bootstrap.sh && ./configure
make mod_siprec-install
```

Drop the config into FS's `autoload_configs`:

```sh
cp autoload_conf/siprec.conf.xml /usr/local/freeswitch/conf/autoload_configs/
```

Reload:

```sh
fs_cli -x 'reload mod_siprec'
```

### Standalone unit tests + lint (no FS required)

The FreeSWITCH-free units are pure C and exercised by a standalone
test target:

```sh
make -f Makefile.test test      # 135 / 135 assertions
make -f Makefile.test fscheck FS_SRC=/usr/src/freeswitch
                                # compile the FS-dependent files, -Werror
make -f Makefile.test lint      # cppcheck --enable=all clean (FS headers not visible)
make -f Makefile.test asan      # ASan + UBSan + LSan clean
make -f Makefile.test coverage  # gcov: HOST_COVERAGE 100% of the FS-free units
```

### Docker load gate (links + dlopens in a real FreeSWITCH)

The unit suite proves the pure builders; it cannot prove the
module links and loads. `tests/load/` builds FreeSWITCH from
source with mod_siprec, boots it, and asserts (via
`module_exists`, not `load`-output parsing) that the module
loaded with every `switch_*` symbol resolved and registered its
four apps:

```sh
tests/load/run.sh   # ~30-45 min FS-from-source build, then the gate
```

### Live SIPREC test (real calls against a minimal SRS)

With that image built, `tests/live/` places real sofia calls inside the
container against a small Python SRS and asserts on what arrives on the
wire:

```sh
tests/live/run.sh   # ~2 min; needs the tests/load image
```

It checks the initial INVITE (`Require: siprec`, `+sip.src`,
multipart body, `a=sendonly`, `a=label:1`, RFC 7865 IDs and AORs), the
pause/resume re-INVITEs (`a=inactive` / `a=sendonly`, SDP only, `o=`
bumped), the RTP (no packets while paused, markers, contiguous sequence,
an 8 kHz clock that keeps running across the pause, from an Opus leg),
`siprec_stop` with an ad-hoc URI, failover past a dead SRS, and a
PCMA call recorded to an SRS that answers PCMU (the payload bytes are
decoded to prove they are μ-law), separate-streams mode (each labelled
stream must carry only its own direction's tone), and an IPv6 answer
(`c=IN IP6 ::1`), and a separate-streams fallback (the SRS declines
the second stream), and a leg whose UUID is a CallSid (`CA` + 32 hex,
as VoiceML originates it) with every app outcome read from
`Application-Response` over the event socket. Interop
with a production SRS remains the operator verification path in
[`tests/README.md`](tests/README.md).

## Configuration

`autoload_conf/siprec.conf.xml`:

```xml
<configuration name="siprec.conf"
               description="SIPREC (RFC 7866) module config">
  <settings>
    <param name="src-enabled" value="true"/>
    <param name="originate-timeout" value="20"/>
    <param name="separate-streams" value="false"/>
  </settings>
  <recording-servers>
    <recording-server name="default">
      <settings>
        <param name="host" value="127.0.0.1"/>
        <param name="port" value="5070"/>
        <param name="transport" value="udp"/>
      </settings>
    </recording-server>
  </recording-servers>
</configuration>
```

`separate-streams` (default `false`) records the two directions as two
labelled streams instead of one mixed stream (see the status table). It
can also be set per `<recording-server>`, which overrides the global
value; ad-hoc URIs use the global value. Enable it only for SRSes that
accept a two-stream SIPREC offer.

`originate-timeout` (seconds, 1-300, default 20) bounds how long each
SRS candidate gets to answer. The SIPREC INVITE is sent from the call's
own thread, so with unreachable SRSes `siprec` can stall the dialplan
for up to this long per failover candidate.

`src-enabled` is the master switch: set it `false` to make the
`siprec` app a logged no-op (nothing forked, no audio transmitted)
without unloading the module — the teardown verbs
(`siprec_pause`/`resume`/`stop`) still work so an in-flight
recording can be retired.

Each `<recording-server>` is validated at load: it needs a `name`
and a `host`; `port` (default 5060) must be 1-65535; `transport` must
be `udp`, `tcp` or `tls`. The host is held to the same character
allowlist as an ad-hoc URI, so a literal IPv6 SRS address (which needs
`[` `]`) is rejected — reach an IPv6 SRS through an AAAA-resolving
hostname. The RTP fork itself handles whichever family the SRS's answer
names. An invalid entry is logged and skipped, and an unknown param
draws a warning.

Multiple `<recording-server>` entries can coexist; the dialplan
chooses one by name. A recording can also target an SRS that is
**not** in this file by passing a SIP URI as a second `siprec`
argument (see below) — useful when the destination is chosen
per call rather than provisioned here.

## Dialplan usage

```xml
<extension name="record-with-siprec">
  <condition>
    <action application="answer"/>
    <action application="siprec" data="default"/>
    <!-- ...the rest of your call flow... -->
  </condition>
</extension>
```

The call's media must already be up (`answer` or `pre_answer`):
`siprec` refuses to start otherwise, rather than implicitly
pre-answering the call and inviting the SRS for a call that may never
connect.

`siprec <handle>` resolves `<handle>` against `siprec.conf`. To
record to an SRS chosen **per call** — with no config entry —
pass a complete SIP URI as a second argument:

```xml
<action application="siprec"
        data="myrec sip:198.51.100.5:5070;transport=tls"/>
<!-- The URI is the per-call SRS; `myrec` is just the handle you
     pass to siprec_pause / siprec_resume / siprec_stop. A SIP URI
     has no spaces, so it stays a single token. udp/tcp use sip:,
     tls uses sips:/;transport=tls. -->
```

The URI must be a `sip:`/`sips:` URI of at most 255 bytes built only
from letters, digits and `-._~%!*+;=:@$`, and must not contain the
`:_:` enterprise-originate separator. Anything else (commas, `|`,
braces, brackets, whitespace, quotes, URI headers after `?`) is refused
rather than originated. If you build this argument from an untrusted
source (e.g. an upstream API), that allowlist is what stops a crafted
URI from injecting an extra originate leg.

A third argument records one side of the leg only: `inbound` is what the
leg receives, `outbound` what it sends, `both` (the default) the two. One
side is always one stream (`a=label:1`), attributed in the metadata to the
participant who speaks on it. Any other word fails the start.

```xml
<action application="siprec"
        data="myrec sip:198.51.100.5:5070 inbound"/>
```

Three more arguments describe the recording the way Twilio's recording
servers expect it:

```
siprec <handle> <uri> both|inbound|outbound <host> <params> <headers>
```

- `<host>`: the streams are labelled `inbound` (what the leg receives) and
  `outbound` (what it sends) instead of `1` and `2`, the participants are
  `sip:inbound@<host>` and `sip:outbound@<host>`, and `both` is two streams
  whatever `separate-streams` says.
- `<params>`: `name=value&name=value`, percent-encoded, or `-`. They go into
  the metadata's `<session>` as `<ExtensionParameters>`.
- `<headers>`: `X-Name=value&+X-Other=value`, percent-encoded, for the
  INVITE; one marked `+` goes on the BYE too. Only `X-` names and printable
  values are taken.

Pause and resume:

```xml
<action application="siprec_pause"  data="default"/>
<!-- RTP fork is gated OFF immediately: no audio leaves the box,
     and a re-INVITE (a=inactive) tells the SRS to expect none.
     The SIP dialog stays up so resume is a fast re-INVITE. -->
<action application="siprec_resume" data="default"/>
```

`siprec_pause` is **PCI-DSS safe**: it pauses the recording bug
natively (`SMBF_PAUSE`) *before* the re-INVITE is even sent, so the
FreeSWITCH core stops feeding audio to the bug entirely — sensitive
audio (a card number / CVV read aloud) is never captured, never
forked, and nothing is buffered to burst out on resume. Wrap the
card-capture step in `siprec_pause` / `siprec_resume`.

Stop a recording outright:

```xml
<action application="siprec_stop" data="default"/>
<!-- detaches the media fork (RTP stops at once) and BYEs the
     SRS leg. Not resumable — start a fresh `siprec` to record
     again. -->
```

Note the argument asymmetry: `siprec_pause` / `siprec_resume` with
no `data` act on the server named `"default"`, but `siprec_stop`
with no `data` stops **every** recording on the leg — the PCI-safe
choice, so a "stop now" can't accidentally leave a second SRS still
receiving audio. Pass a `<recording_server>` name to `siprec_stop`
to stop just that one.

Hang-up tears any remaining recording dialog down automatically —
the module installs an `on_hangup` state handler when the
recording starts, so an explicit `siprec_stop` is optional.

If the SRS ends the recording dialog itself (it sends BYE, for
example when it shuts down or reaps an idle session) or the
recording leg otherwise fails, the leg's own hangup handler stops
the RTP fork on its next tick, so no audio is sent to a port the SRS
may have handed to another call. The call continues unrecorded;
`siprec` under the same handle then starts a fresh recording
(instead of answering `exists`), and pause/resume report `failed`.

### App outcomes

Dialplan apps return nothing, so each app publishes one outcome word
before it returns, on every path:

| App | Variable | Outcomes |
|-----|----------|----------|
| `siprec` | `siprec_start_status` | `success` (the SRS answered and the media fork attached), `exists` (this leg already records under that handle; it keeps running, nothing new starts), `failed` (nothing is recording for this start) |
| `siprec_pause` | `siprec_pause_status` | `success`, `failed` |
| `siprec_resume` | `siprec_resume_status` | `success`, `failed` |
| `siprec_stop` | `siprec_stop_status` | `success` (at least one recording torn down), `no_recording` |

The same word is also the app's `current_application_response`.
FreeSWITCH clears that before every application and reports it as
`Application-Response` in the app's own `CHANNEL_EXECUTE_COMPLETE`, so
a controller driving calls over the event socket should read it from
that event: it always belongs to that execution. The named variable
is for dialplan logic after the app; it is unset while the app runs.

A `failed` pause of a recording that exists still leaves its fork
gated (no audio leaves the box); a `failed` pause or resume for a
handle with no recording means nothing was recording under it.

## Architecture

```
                                 ┌─────────────────────┐
                                 │   FreeSWITCH        │
                                 │                     │
   carrier ──────────RTP─────────┤  original call leg  │
                                 │      │              │
                                 │      ▼              │
                                 │  ┌────────────┐     │
                                 │  │ media bug  │     │
                                 │  │ (siprec)   │     │
                                 │  └────────────┘     │
                                 │      │              │
                                 │      ▼              │
                                 │  PCMU/PCMA encode   │
                                 │  RFC 3550 RTP pack  │
                                 │      │              │
                                 │      ▼              │
                                 │  recording leg ─────┼─INVITE─┐
                                 │  (sofia originate)  │ +RTP   │
                                 └─────────────────────┘        │
                                                                ▼
                                                         ┌─────────────┐
                                                         │ SRS         │
                                                         │ (siprec-    │
                                                         │  receiver,  │
                                                         │  ClearIP,   │
                                                         │  Genesys,   │
                                                         │  NICE, ...) │
                                                         └─────────────┘
```

Files:

- **`mod_siprec.{c,h}`** — module entry, app dispatch, config load.
- **`recording_session.{c,h}`** — start / stop session lifecycle,
  state-handler binding.
- **`siprec_invite.{c,h}`** — SIP INVITE / BYE / re-INVITE via
  FreeSWITCH's sofia profile.
- **`siprec_media.{c,h}`** — media bug callback + RFC 3550 RTP
  fork; encodes via the `siprec_g711` lookup tables.
- **`siprec_uri.{c,h}`** — allowlist validation of per-call SRS
  URIs before they reach the originate dial string.
- **`siprec_g711.{c,h}`** — G.711 µ-law / A-law reference encoders
  + the branch-free lookup tables the media hot path uses (built
  once at module load, bit-identical to the reference encoders).
- **`siprec_sdp.{c,h}`** — [RFC 7866 §7][rfc7866-7] parser for the
  SRS's SDP answer (endpoints + payload type).
- **`siprec_metadata.{c,h}`** — [RFC 7865 Appendix A][rfc7865]
  schema-conformant metadata XML builder with full XML-entity
  escaping.
- **`siprec_test.c`** — unit-test assertions for the FS-free units.
- **`autoload_conf/siprec.conf.xml`** — module config schema.
- **[`ARCHITECTURE.md`](ARCHITECTURE.md)** — phase plan + RFC mapping.
- **[`tests/README.md`](tests/README.md)** — operator field-test
  checklist for first deploy.

## Contributing

Issues and PRs welcome. Two things to keep in mind:

1. **The `siprec_*` helper units other than invite/media are pure C.**
   Any change to them must keep `make -f Makefile.test test`,
   `lint`, `asan` and `coverage` green.
2. **The FS-dependent files** (`mod_siprec.c`, `recording_session.c`,
   `siprec_invite.c`, `siprec_media.c`) must pass `make -f
   Makefile.test fscheck`. They have no behavioural tests, so use the
   `tests/README.md` field-test checklist on a live build before
   merging behaviour changes. Indentation follows `.editorconfig`.

## Why this fork

This module started as a fork of
[StefanYohansson/mod_siprec][upstream]. The upstream readme
describes itself as an "initial idea, not working yet" and the
code reflects that: dispatching the `siprec` app crashed
FreeSWITCH within a few hundred milliseconds because of an
uninitialised memory pool, a NULL key into APR's hash, a
duplicate-detect lookup against the wrong hash, and a double-
free of an XML child after its parent had already been released.

This fork:

- fixes those four crash bugs on the dispatch path,
- fixes two memory-pool leaks on the start/stop paths,
- replaces the empty stub of `start_recording_session` with a
  full SRC pipeline (multipart MIME, SDP, metadata XML, INVITE,
  media bug, RTP fork, BYE),
- ships a unit test suite that runs in ~0.2 s with no FreeSWITCH
  dependency, plus a `cppcheck --enable=all
  --check-level=exhaustive` clean codebase.

The full feature set (RFC 7865 metadata, RFC 7866 §6.4 pause /
resume, RFC 7866 §5.2.1 `+sip.src` Contact tag, RFC 7866 §8.5
`a=label:1`, etc.) is documented in the **Status** table near
the top of this file.

[upstream]: https://github.com/StefanYohansson/mod_siprec

## 🙌 Contributors

We welcome contributions! Thanks to these awesome people:

- [Michael Mavroudis](https://github.com/mavroudis) - Lead Developer & Architect

## 💖 Sponsors

Proudly supported by:

| Sponsor | Contribution |
|---------|--------------|
| [VoiceTel Communications](http://www.voicetel.com) | Primary development and testing infrastructure |

## 📄 License

This project is licensed under the MIT License - see the [LICENSE](LICENSE) file for details.

Files derived from the original
[StefanYohansson/mod_siprec][upstream] (which is itself derived
from FreeSWITCH) retain their MPL 1.1 license headers and are
dual-licensed under MPL 1.1 / MIT. New files written for this
fork (`siprec_sdp.*`, `siprec_metadata.*`, `siprec_invite.*`,
`siprec_media.*`, `siprec_g711.*`, `siprec_sb.*`, `siprec_uri.*`,
`siprec_test.c`) are MIT only.
