#!/usr/bin/env python3
"""Assertions for the live test: reads srs.py's JSON capture and the
FreeSWITCH log, prints one OK/FAIL line per check, exits non-zero on any
failure.

    check.py main     <capture.json> <fs.log>   full pause/resume call
    check.py stop     <capture.json> <fs.log>   ad-hoc URI + siprec_stop
    check.py failover <capture.json> <fs.log>   dead primary, live backup
    check.py codec    <capture.json> <fs.log>   PCMA call, SRS answers PCMU
    check.py separate <capture.json> <fs.log>   separate RX/TX streams
    check.py inbound|outbound <capture.json> <fs.log>  one side only
    check.py named|namedout <capture.json> <fs.log>  Twilio-compatible form
    check.py sideways <capture.json> <fs.log>   unknown track
    check.py ipv6     <capture.json> <fs.log>   SRS answers c=IN IP6 ::1
    check.py fallback <capture.json> <fs.log>   separate requested, 2nd declined
    check.py srsbye   <capture.json> <fs.log>   SRS ends the dialog; restart
    check.py unload   <capture.json> <fs.log>   module unloaded mid-recording
    check.py reloaded <capture.json> <fs.log>   the reloaded module records
    check.py callsid  <capture.json> <fs.log> <callsid> <events.json>
                                                CallSid-shaped channel UUID and
                                                each app's Application-Response
"""
import base64
import binascii
import json
import math
import os
import re
import sys
import xml.etree.ElementTree as ET

mode, capture, fslog_path = sys.argv[1], sys.argv[2], sys.argv[3]
data = json.load(open(capture))
fslog = open(fslog_path, errors="replace").read()
sip, rtp = data["sip"], data["rtp"]
fails = 0


def check(cond, what, detail=""):
    global fails
    print(("OK   " if cond else "FAIL ") + what + (f"  [{detail}]" if detail else ""))
    if not cond:
        fails += 1
    return cond


def hdr(msg, name):
    return [v for k, v in msg["headers"] if k.lower() == name.lower()]


def o_version(body):
    m = re.search(r"^o=\S+ \S+ (\d+) ", body, re.M)
    return int(m.group(1)) if m else None


invites = [m for m in sip if m["method"] == "INVITE"]
byes = [m for m in sip if m["method"] == "BYE"]

if mode == "stop":
    # siprec <handle> <uri> (ad-hoc SRS), 2 s, siprec_stop (no arg), 3 s, hangup.
    check(len(invites) == 1, "ad-hoc URI: SRS received the INVITE", f"{len(invites)}")
    check(len(byes) == 1, "siprec_stop: SRS received BYE", f"{len(byes)}")
    if invites and byes:
        rec = byes[0]["t"] - invites[0]["t"]
        check(1.5 < rec < 3.0, "BYE sent by siprec_stop, not at hangup", f"{rec:.2f}s after INVITE")
        late = [p for p in rtp if p[0] > byes[0]["t"] + 0.1]
        check(len(late) == 0, "no RTP after siprec_stop", f"{len(late)}")
    check(len(rtp) > 50, "RTP flowed before stop", f"{len(rtp)}")
    # This scenario's siprec_stop has no handle; the callsid scenario's
    # deliberate second "siprec_stop cb" logs "... for server cb".
    check(re.search(r"no active recording to stop\r?$", fslog, re.M) is None,
          "siprec_stop found the recording")
    check("by another module mid-call" not in fslog, "no unexpected mid-call bug removal")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

def ulaw(b):
    b = ~b & 0xFF
    v = ((((b & 0x0F) << 3) + 0x84) << ((b >> 4) & 7)) - 0x84
    return -v if b & 0x80 else v


def alaw(b):
    b ^= 0x55
    e, m = (b >> 4) & 7, b & 0x0F
    v = (m << 4) + 8 if e == 0 else ((m << 4) + 0x108) << (e - 1)
    return v if b & 0x80 else -v


def tone_purity(pkts, decode, freq=440.0):
    """Fraction of the decoded signal's power at `freq` (1.0 = pure tone)."""
    x = [decode(b) for p in pkts for b in bytes.fromhex(p[7])]
    if not x:
        return 0.0
    c = sum(v * math.cos(2 * math.pi * freq * i / 8000) for i, v in enumerate(x))
    s_ = sum(v * math.sin(2 * math.pi * freq * i / 8000) for i, v in enumerate(x))
    power = sum(v * v for v in x) / len(x)
    return (2 * math.hypot(c, s_) / len(x)) ** 2 / 2 / power if power else 0.0


if mode == "codec":
    # Regression for GitHub issue #5: the call is PCMA, the SRS answers
    # PCMU; the fork must send PCMU, in the header AND in the bytes.
    check(re.search(r"Set Codec sofia/internal/siprec_tone\S* PCMA/8000", fslog) is not None,
          "source call negotiated PCMA")
    check(len(rtp) > 50, "RTP received", f"{len(rtp)}")
    check({p[4] for p in rtp} == {0}, "payload type is PCMU/0 as answered", str({p[4] for p in rtp}))
    mid = rtp[len(rtp) // 4: len(rtp) // 4 + 40]
    pu, pa = tone_purity(mid, ulaw), tone_purity(mid, alaw)
    check(pu > 0.9 and pu > pa, "payload bytes are mu-law (decode to the 440 Hz tone)",
          f"mu-law purity {pu:.3f}, a-law purity {pa:.3f}")
    check(not re.search(r"no usable answer SDP|answer carried no usable payload type", fslog),
          "answer SDP parsed (no codec fallback)")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

def audio_sections(body):
    sdp = body[body.find("v=0"):]
    sdp = re.split(r"(?m)^--", sdp)[0]          # stop at a multipart boundary
    return [sec for sec in re.split(r"(?m)^(?=m=)", sdp)[1:] if sec.startswith("m=audio")]


def directions(sec):
    return re.findall(r"(?m)^a=(sendonly|recvonly|inactive|sendrecv)\r?$", sec)


if mode == "separate":
    # siprec sep (separate-streams=true) -> 3 s -> pause -> 2 s -> resume -> 2.5 s.
    # The recorded leg is the outbound (calling) leg. Its far end plays
    # 440 Hz and the leg itself plays 1000 Hz, so label 1 (what the leg
    # receives) must carry only 440 Hz and label 2 (what it sends) only
    # 1000 Hz.
    if not check(len(invites) == 3, "INVITE + pause + resume re-INVITEs", f"{len(invites)}"):
        sys.exit(1)
    for name, msg, want in (("initial", invites[0], "sendonly"), ("pause", invites[1], "inactive"),
                            ("resume", invites[2], "sendonly")):
        secs = audio_sections(msg["body"])
        check(len(secs) == 2, f"{name} offer has two m=audio sections", f"{len(secs)}")
        for i, sec in enumerate(secs[:2]):
            check(re.search(rf"(?m)^a=label:{i + 1}\r?$", sec) is not None,
                  f"{name} offer stream {i + 1} carries a=label:{i + 1}")
            check(directions(sec) == [want], f"{name} offer stream {i + 1} is a={want} (once)",
                  str(directions(sec)))

    m = re.search(r"<\?xml.*?</recording>", invites[0]["body"], re.S)
    ns = "{urn:ietf:params:xml:ns:recording:1}"
    if check(m is not None, "metadata present"):
        root = ET.fromstring(m.group(0))
        labels = {st.get("stream_id"): (st.findtext(ns + "label") or "") for st in root.iter(ns + "stream")}
        check(sorted(labels.values()) == ["1", "2"], "metadata declares streams labelled 1 and 2",
              str(sorted(labels.values())))
        aor = {p_.get("participant_id"): p_.find(ns + "nameID").get("aor") for p_ in root.iter(ns + "participant")}
        owner = {}
        for a in root.iter(ns + "participantstreamassoc"):
            for snd in a.iter(ns + "send"):
                owner[labels.get(snd.text.strip())] = aor.get(a.get("participant_id"), "")
        check("siprec_tone" in owner.get("1", ""), "label 1 (received audio) is attributed to the far end",
              owner.get("1", ""))
        check(owner.get("1") != owner.get("2"), "labels 1 and 2 belong to different participants")

    pause_t, resume_t = invites[1]["t"], invites[2]["t"]
    per = {i: [p_ for p_ in rtp if p_[8] == i] for i in (0, 1)}
    # #796: each stream leaves from the port its m= line offered (symmetric
    # RTP), so an SRS behind NAT receives it; stream 2 is not on port 9.
    offered = [int(re.match(r"m=audio (\d+)", sec).group(1)) for sec in audio_sections(invites[0]["body"])[:2]]
    check(len(offered) == 2 and offered[1] != 9, "stream 2 offers a real port, not 9", str(offered))
    for i in (0, 1):
        srcs = sorted({p_[9] for p_ in per[i] if len(p_) > 9})
        check(len(offered) == 2 and srcs == [offered[i]], f"stream {i + 1} is sent from its offered port",
              f"sent from {srcs}, offered {offered[i] if len(offered) > i else None}")
    for i in (0, 1):
        st = per[i]
        check(len(st) > 100, f"stream {i + 1} received RTP", f"{len(st)}")
        if not st:
            continue
        check(not [p_ for p_ in st if pause_t + 0.1 < p_[0] < resume_t - 0.05],
              f"stream {i + 1}: no RTP while paused")
        check(all(((b[1] - a[1]) & 0xFFFF) == 1 for a, b in zip(st, st[1:])),
              f"stream {i + 1}: contiguous sequence numbers")
        # The recorded leg runs playback, and FreeSWITCH's own playback
        # stalls the channel thread at times (seen identically without
        # siprec), so wall-clock rate isn't a property of the module here.
        # Check what the module controls: 160 per 20 ms packet inside a
        # talkspurt, and the pause gap carried into the timestamp.
        steps_ok = all(((b[2] - a[2]) & 0xFFFFFFFF) == 160
                       for a, b in zip(st, st[1:]) if not b[3])
        check(steps_ok, f"stream {i + 1}: timestamp steps 160 per packet within talkspurts")
        before = [p_ for p_ in st if p_[0] < pause_t]
        after = [p_ for p_ in st if p_[0] > pause_t + 0.1]
        if before and after:
            wall = after[0][0] - before[-1][0]
            ts = ((after[0][2] - before[-1][2]) & 0xFFFFFFFF) / 8000.0
            check(abs(ts - wall) < 0.25 * wall, f"stream {i + 1}: RTP clock advances across the pause",
                  f"ts {ts:.2f}s vs wall {wall:.2f}s")
        check(len({p_[5] for p_ in st}) == 1, f"stream {i + 1}: single SSRC")
    if per[0] and per[1]:
        check(per[0][0][5] != per[1][0][5], "the two streams have different SSRCs")
        d0 = (per[0][-1][2] - per[0][0][2]) & 0xFFFFFFFF
        d1 = (per[1][-1][2] - per[1][0][2]) & 0xFFFFFFFF
        check(abs(d0 - d1) <= 320, "the two streams share one clock", f"{d0} vs {d1}")
        mid0 = per[0][len(per[0]) // 4: len(per[0]) // 4 + 40]
        mid1 = per[1][len(per[1]) // 4: len(per[1]) // 4 + 40]
        p0_440, p0_1k = tone_purity(mid0, ulaw, 440.0), tone_purity(mid0, ulaw, 1000.0)
        p1_440, p1_1k = tone_purity(mid1, ulaw, 440.0), tone_purity(mid1, ulaw, 1000.0)
        check(p0_440 > 0.9 and p0_1k < 0.05, "label 1 carries only the far end (440 Hz)",
              f"440 {p0_440:.3f}, 1000 {p0_1k:.3f}")
        check(p1_1k > 0.9 and p1_440 < 0.05, "label 2 carries only the near end (1000 Hz)",
              f"1000 {p1_1k:.3f}, 440 {p1_440:.3f}")
    m2 = re.findall(r"RTP fork stream\[(\d)\] .* closing: (\d+) packets sent, (\d+) send failures", fslog)
    check(sorted({x[0] for x in m2}) == ["0", "1"] and all(x[2] == "0" for x in m2),
          "both forks closed with no send failures", str(m2[-2:]))
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode in ("inbound", "outbound"):
    # siprec one <uri> inbound|outbound -> 3 s. The far end plays 440 Hz,
    # the recorded (outbound) leg itself 1000 Hz.
    mine, other = (440.0, 1000.0) if mode == "inbound" else (1000.0, 440.0)
    if not check(len(invites) == 1, "SRS received one INVITE", f"{len(invites)}"):
        sys.exit(1)
    secs = audio_sections(invites[0]["body"])
    check(len(secs) == 1 and directions(secs[0]) == ["sendonly"], "the offer has one sendonly stream", f"{len(secs)}")
    m = re.search(r"<\?xml.*?</recording>", invites[0]["body"], re.S)
    ns = "{urn:ietf:params:xml:ns:recording:1}"
    if check(m is not None, "metadata present"):
        root = ET.fromstring(m.group(0))
        aor = {p_.get("participant_id"): p_.find(ns + "nameID").get("aor") for p_ in root.iter(ns + "participant")}
        senders = [aor.get(a.get("participant_id"), "") for a in root.iter(ns + "participantstreamassoc")
                   if a.find(ns + "send") is not None]
        check(len(senders) == 1 and ("siprec_tone" in senders[0]) == (mode == "inbound"),
              "the stream is attributed to the side that speaks", str(senders))
    check(len(rtp) > 100 and {p_[8] for p_ in rtp} == {0}, "RTP on one stream", f"{len(rtp)}")
    check(all(((b[1] - a[1]) & 0xFFFF) == 1 for a, b in zip(rtp, rtp[1:])), "contiguous sequence numbers")
    mid = rtp[len(rtp) // 4: len(rtp) // 4 + 40]
    good, bad = tone_purity(mid, ulaw, mine), tone_purity(mid, ulaw, other)
    check(good > 0.9 and bad < 0.05, f"only the {mode} side is recorded", f"own tone {good:.3f}, other side {bad:.3f}")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode == "sideways":
    check(not invites and not rtp, "an unknown track starts nothing", f"{len(invites)} INVITE, {len(rtp)} RTP")
    check(re.search(r"unknown track '?sideways'? ", fslog) is not None, "and is logged")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode in ("named", "namedout"):
    # siprec tw <uri> both|outbound vml.voice.tel <params> <headers> -> 3 s -> pause.
    sides = ["inbound", "outbound"] if mode == "named" else ["outbound"]
    if not check(len(invites) == 2, "INVITE and the pause re-INVITE", f"{len(invites)}"):
        sys.exit(1)
    for name, msg, want in (("initial", invites[0], "sendonly"), ("pause", invites[1], "inactive")):
        secs = audio_sections(msg["body"])
        labels = [re.findall(r"(?m)^a=label:(\S+)", sec) for sec in secs]
        check(labels == [[x] for x in sides], f"{name} offer: one labelled stream per side", str(labels))
        check(all(directions(sec) == [want] for sec in secs), f"{name} offer is a={want}")
    m = re.search(r"<\?xml.*?</recording>", invites[0]["body"], re.S)
    ns, ext = "{urn:ietf:params:xml:ns:recording:1}", "{http://twilio.com/siprec}"
    root = ET.fromstring(m.group(0))
    who = {p_.get("participant_id"): p_.find(ns + "nameID").get("aor") for p_ in root.iter(ns + "participant")}
    check(sorted(who.values()) == [f"sip:{x}@vml.voice.tel" for x in sides], "participants are the sides", str(sorted(who.values())))
    label = {st.get("stream_id"): st.findtext(ns + "label") for st in root.iter(ns + "stream")}
    got = {}
    for a in root.iter(ns + "participantstreamassoc"):
        got[who[a.get("participant_id")].split(":")[1].split("@")[0]] = (
            [label[x.text] for x in a.iter(ns + "send")], [label[x.text] for x in a.iter(ns + "recv")])
    want = {x: ([x], [y for y in sides if y != x]) for x in sides}
    check(got == want, "each side sends its stream and hears the other", str(got))
    params = [(x.get("name"), x.get("value")) for x in root.find(ns + "session").iter(ext + "Parameter")]
    check(params == [("name", "my rec"), ("connectorName", "tw"), ("k", "a<b&c")], "parameters", str(params))
    check((hdr(invites[0], "X-Twilio-AccountSid"), hdr(invites[0], "X-Twilio-CallSid")) == (["ACtest"], ["CAtest"]), "headers on the INVITE")
    check(len(byes) == 1 and hdr(byes[0], "X-Twilio-CallSid") == ["CAtest"] and not hdr(byes[0], "X-Twilio-AccountSid"),
          "the marked header alone on the BYE")
    # #771: the BYE carries Twilio's partial metadata. Needs the mod_sofia
    # patch that sends sip_send_bye_* (callBroadcast freeswitch/patches);
    # a vanilla mod_sofia sends a bare BYE, so the check runs on request.
    if os.environ.get("SIPREC_EXPECT_BYE_BODY") == "1" and byes:
        bm = re.search(r"<\?xml.*?</recording>", byes[0]["body"], re.S)
        if check(bm is not None and "multipart/mixed" in (hdr(byes[0], "Content-Type") or [""])[0], "the BYE carries multipart metadata",
                 str(hdr(byes[0], "Content-Type"))):
            broot = ET.fromstring(bm.group(0))
            sess = root.find(ns + "session").get("session_id")
            check(broot.findtext(ns + "datamode") == "partial", "BYE metadata is partial")
            bsess = broot.find(ns + "session")
            stop = bsess.findtext(ns + "stop-time") if bsess is not None else None
            check(bsess is not None and bsess.get("session_id") == sess and stop, "BYE names the INVITE's session with a stop-time", str(stop))
            assoc = [(a_.get("participant_id"), a_.get("session_id"), a_.findtext(ns + "disassociate-time")) for a_ in broot.iter(ns + "participantsessionassoc")]
            check(sorted(x[0] for x in assoc) == sorted(who) and all(x[1] == sess and x[2] == stop for x in assoc),
                  "one disassociation per participant, at the stop-time", str(len(assoc)))
            check(re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{9}Z", stop or "") is not None, "times carry nine fractional digits", str(stop))
        check(hdr(byes[0], "Require") == ["siprec"], "Require: siprec on the BYE", str(hdr(byes[0], "Require")))
    for i, side in enumerate(sides):
        st = [p_ for p_ in rtp if p_[8] == i]
        mine, other = (440.0, 1000.0) if side == "inbound" else (1000.0, 440.0)
        mid = st[len(st) // 4: len(st) // 4 + 40]
        good, bad = tone_purity(mid, ulaw, mine), tone_purity(mid, ulaw, other)
        check(len(st) > 100 and good > 0.9 and bad < 0.05, f"stream {side} carries that side alone", f"{len(st)} packets, {good:.3f}, {bad:.3f}")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode == "ipv6":
    # The SRS answers c=IN IP6 ::1; the fork must parse it and send RTP
    # over an AF_INET6 socket (the capture's rtp list comes from an
    # ::1-bound socket).
    check(len(invites) >= 1, "SRS received the INVITE", f"{len(invites)}")
    check("remote=::1" in fslog, "module parsed the IPv6 answer endpoint")
    check(len(rtp) > 50, "RTP delivered to the IPv6 endpoint", f"{len(rtp)}")
    check({p_[4] for p_ in rtp} <= {0, 8}, "payload type is G.711", str({p_[4] for p_ in rtp}))
    check("aborting media attach" not in fslog, "IPv6 endpoint accepted (no attach abort)")
    check("is not an IP address" not in fslog, "IPv6 endpoint classified as an IP address")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode == "fallback":
    # separate-streams requested but the SRS answers the 2nd m=audio with
    # port 0. The module must fall back to one mixed stream and say so.
    check(re.search(r"separate streams requested but .*did not accept both", fslog) is not None,
          "fallback logged a clear reason")
    check(len([p_ for p_ in rtp if p_[8] == 1]) == 0, "no RTP on the declined stream (port 2)")
    st = [p_ for p_ in rtp if p_[8] == 0]
    check(len(st) > 50, "mixed RTP flowed on stream 1", f"{len(st)}")
    mids = st[len(st) // 4: len(st) // 4 + 40]
    p440, p1000 = tone_purity(mids, ulaw, 440.0), tone_purity(mids, ulaw, 1000.0)
    check(p440 > 0.2 and p1000 > 0.2,
          "the fallback stream is the mix of both ends (440 Hz and 1000 Hz)",
          f"440 {p440:.2f}, 1000 {p1000:.2f}")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode == "callsid":
    # VoiceML originates with origination_uuid=<CallSid>, "CA" + 32
    # hex: the metadata must preserve those same 16 identity bytes. Then
    # each app's outcome, as a control plane reads it from its
    # CHANNEL_EXECUTE_COMPLETE.
    callsid, events = sys.argv[4], json.load(open(sys.argv[5]))
    check("could not derive RFC 7865 metadata IDs" not in fslog, "metadata IDs derived")
    lm = re.search(r"channel UUID (\S+) is not a UUID; metadata session_id (\S+) is fresh UUID (\S+)", fslog)
    check(lm is None, "CallSid did not fall back to a random session identity")
    check(len(invites) == 3, "one recording: INVITE + pause + resume (the duplicate start sent nothing)",
          f"{len(invites)}")
    check(len(byes) == 1, "siprec_stop: SRS received BYE", f"{len(byes)}")
    check(len(rtp) > 50, "RTP flowed", f"{len(rtp)}")
    if invites:
        xm = re.search(r"<\?xml.*?</recording>", invites[0]["body"], re.S)
        sess = None
        if xm:
            el = ET.fromstring(xm.group(0)).find("{urn:ietf:params:xml:ns:recording:1}session")
            sess = el.get("session_id") if el is not None else None
        check(sess is not None, "metadata session_id is present", str(sess))
        if sess:
            check(base64.b64decode(sess) == bytes.fromhex(callsid[2:]),
                  "session_id preserves the CallSid identity")
    want = [("siprec", "success"), ("siprec", "exists"), ("siprec", "failed"),
            ("siprec_pause", "success"), ("siprec_resume", "success"),
            ("siprec_stop", "success"), ("siprec_stop", "no_recording")]
    mine = [e for e in events if e["Unique-ID"] == callsid]
    got = [(e["Application"], e["Application-Response"]) for e in mine]
    check(got == want, "each app's Application-Response, in order", str(got))
    var = {"siprec": "start", "siprec_pause": "pause", "siprec_resume": "resume", "siprec_stop": "stop"}
    check(all(e[f"variable_siprec_{var[e['Application']]}_status"] == e["Application-Response"] for e in mine),
          "each app's named variable matches its Application-Response")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode == "srsbye":
    # siprec -> SRS BYEs 2 s after ACK -> (4 s in) siprec again -> 3 s.
    sent = [m for m in sip if m["method"] == "SENT-BYE"]
    if not check(len(sent) == 1, "SRS sent BYE on the first dialog", f"{len(sent)}"):
        sys.exit(1)
    bye_t = sent[0]["t"]
    calls = []
    for m in invites:
        cid = hdr(m, "Call-ID")[0]
        if cid not in calls:
            calls.append(cid)
    check(len(calls) == 2, "the second start opened a new recording dialog", f"{len(calls)}")
    first = [p for p in rtp if p[0] < bye_t]
    check(len(first) > 50, "RTP flowed before the SRS BYE", f"{len(first)}")
    if first:
        ssrc = first[-1][5]
        late = [p for p in rtp if p[5] == ssrc and p[0] > bye_t + 0.5]
        check(len(late) == 0, "the first fork stopped after the SRS BYE", f"{len(late)} late packets")
        second = [p for p in rtp if p[5] != ssrc and p[0] > bye_t]
        check(len(second) > 50, "the replacement recording forked RTP", f"{len(second)}")
    check(re.search(r"recording leg for default-\S+ ended \(NORMAL_CLEARING\); stopping its RTP fork", fslog)
          is not None, "the leg's hangup handler saw the SRS-side end")
    check("recording leg ended; RTP fork stopped" in fslog, "the fork removed itself")
    check(re.search(r"replacing recording default-\S+, whose SRS leg had ended", fslog) is not None,
          "the second start replaced the dead recording")
    check("by another module mid-call" not in fslog, "no unexpected mid-call bug removal")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode == "long":
    # siprec -> 9 s, no re-INVITE -> hangup, with rtp-timeout-sec=6 on the
    # profile and no RTP from the SRS.
    check(len(invites) == 1 and len(byes) == 1, "one recording dialog", f"{len(invites)} INVITE, {len(byes)} BYE")
    if invites and byes:
        span = byes[0]["t"] - invites[0]["t"]
        check(span > 8.0, "the recording leg outlived the profile's media timeout", f"BYE {span:.1f}s after INVITE")
    check(len(rtp) > 400, "RTP flowed the whole call", f"{len(rtp)}")
    check(not re.search(r"sip:\S+:5070 \[CS_PARK\] \[MEDIA_TIMEOUT\]", fslog),
          "no recording leg was hung up with MEDIA_TIMEOUT")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode == "unload":
    # siprec -> 3 s -> unload mod_siprec -> load -> call hangs up at 7.5 s.
    import os
    check(len(invites) == 1, "SRS received the INVITE", f"{len(invites)}")
    check(len(byes) == 1, "unload ended the recording with a BYE", f"{len(byes)}")
    if invites and byes:
        rec = byes[0]["t"] - invites[0]["t"]
        check(2.0 < rec < 5.5, "BYE came at the unload, not the hangup", f"{rec:.1f}s after INVITE")
        late = [p for p in rtp if p[0] > byes[0]["t"] + 0.5]
        check(len(late) == 0, "no RTP after the unload BYE", f"{len(late)}")
    check(os.path.exists(os.path.join(os.path.dirname(capture), "unload-alive")),
          "FreeSWITCH survived the call's hangup after the module was swapped")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode == "reloaded":
    check(len(invites) >= 1, "the reloaded module sent an INVITE", f"{len(invites)}")
    check(len(rtp) > 100, "and forked RTP", f"{len(rtp)}")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if mode == "failover":
    # recording-server "fo": dead primary, then this SRS.
    check("failover attempt 2" in fslog, "failover tried the second candidate")
    check("failover succeeded on attempt 2" in fslog, "failover succeeded on the backup")
    check(len(invites) == 1 and len(byes) == 1, "backup SRS got INVITE and BYE",
          f"{len(invites)} INVITE, {len(byes)} BYE")
    check(len(rtp) > 50, "RTP flowed to the backup", f"{len(rtp)}")
    print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
    sys.exit(1 if fails else 0)

if not check(len(invites) >= 1, "SRS received the SIPREC INVITE", f"{len(invites)} INVITEs"):
    sys.exit(1)
initial, reinvites = invites[0], invites[1:]
ib = initial["body"]

# ---- initial INVITE (RFC 7866 §6.1, §5.2.1, §7.4, §8.5, §6.1.2)
check(any("siprec" in v for v in hdr(initial, "Require")), "INVITE carries Require: siprec")
ct = (hdr(initial, "Content-Type") or [""])[0]
check(ct.startswith("multipart/mixed"), "INVITE body is multipart/mixed", ct)
contact = (hdr(initial, "Contact") or hdr(initial, "m") or [""])[0]
check(re.search(r">\s*;.*\+sip\.src", contact) is not None,
      "Contact carries +sip.src as a header param", contact)
sdp_part = ib[ib.find("v=0"):]
check(re.search(r"^a=sendonly\r?$", sdp_part, re.M) is not None, "initial offer is a=sendonly")
check(re.search(r"^a=label:1\r?$", sdp_part, re.M) is not None, "initial offer carries a=label:1")
check("application/rs-metadata+xml" in ib, "metadata part present")
check("Content-Disposition: recording-session" in ib, "metadata part has Content-Disposition: recording-session")

# ---- metadata (RFC 7865)
m = re.search(r"<\?xml.*?</recording>", ib, re.S)
ids_ok, aors_ok, xml_ok = True, True, False
if m:
    try:
        root = ET.fromstring(m.group(0))
        xml_ok = True
        for el in root.iter():
            vals = [v for k, v in el.attrib.items() if k.endswith("_id")]
            tag = el.tag.split("}")[-1]
            if tag in ("group-ref", "send", "recv"):
                vals.append((el.text or "").strip())
            for v in vals:
                try:
                    if len(base64.b64decode(v, validate=True)) != 16:
                        ids_ok = False
                except (binascii.Error, ValueError):
                    ids_ok = False
            if tag == "nameID" and not re.match(r"^(sips?|tel):", el.attrib.get("aor", "")):
                aors_ok = False
    except ET.ParseError as e:
        print("     metadata parse error:", e)
check(xml_ok, "metadata XML parses")
check(xml_ok and ids_ok, "every metadata ID is base64 of a 16-byte UUID (RFC 7865 §6.9)")
check(xml_ok and aors_ok, "every <nameID aor> is a sip:/sips:/tel: URI")

# ---- pause / resume re-INVITEs (RFC 7866 §6.4)
check(len(reinvites) == 2, "exactly two re-INVITEs (pause, resume)", f"{len(reinvites)}")
if len(reinvites) == 2:
    pz, rs = reinvites
    check(re.search(r"^a=inactive\r?$", pz["body"], re.M) is not None, "pause re-INVITE offers a=inactive")
    check(re.search(r"^a=sendonly\r?$", rs["body"], re.M) is not None, "resume re-INVITE offers a=sendonly")
    for name, r in (("pause", pz), ("resume", rs)):
        rct = (hdr(r, "Content-Type") or [""])[0]
        check(rct.startswith("application/sdp"), f"{name} re-INVITE carries SDP only (no metadata)", rct)
        check(re.search(r"^a=label:1\r?$", r["body"], re.M) is not None, f"{name} re-INVITE keeps a=label:1")
    v0, v1, v2 = o_version(sdp_part), o_version(pz["body"]), o_version(rs["body"])
    check(None not in (v0, v1, v2) and v0 < v1 < v2, "o= session-version increases", f"{v0} {v1} {v2}")
check(len(byes) >= 1, "SRS received BYE")
check(not re.search(r"no usable answer SDP|answer carried no usable payload type", fslog),
      "answer SDP parsed (no codec fallback)")

# ---- RTP (RFC 3550 / 3551)
check(len(rtp) > 100, "RTP received", f"{len(rtp)} packets")
if rtp and len(reinvites) == 2:
    pause_t, resume_t = reinvites[0]["t"], reinvites[1]["t"]
    before = [p for p in rtp if p[0] < pause_t]
    during = [p for p in rtp if pause_t + 0.1 < p[0] < resume_t - 0.05]
    # The fork re-opens as the resume re-INVITE is sent, so resumed RTP
    # can reach the SRS a moment before that re-INVITE does: the first
    # resumed packet is the first one after the pause gap.
    after = [p for p in rtp if p[0] > pause_t + 0.1]
    check(len(before) > 50, "RTP flowed before pause", f"{len(before)}")
    check(len(during) == 0, "no RTP while paused (PCI gate)", f"{len(during)}")
    check(len(after) > 50, "RTP flowed after resume", f"{len(after)}")
    check({p[4] for p in rtp} == {0}, "payload type is PCMU/0 as answered", str({p[4] for p in rtp}))
    check(len({p[5] for p in rtp}) == 1, "single SSRC")
    check(rtp[0][3] == 1, "marker bit on the first packet")
    if after:
        check(after[0][3] == 1, "marker bit on the first packet after resume")
    seq_ok = all(((b[1] - a[1]) & 0xFFFF) == 1 for a, b in zip(rtp, rtp[1:]))
    check(seq_ok, "sequence numbers are contiguous")
    if before and after:
        wall = after[0][0] - before[-1][0]
        ts = ((after[0][2] - before[-1][2]) & 0xFFFFFFFF) / 8000.0
        check(abs(ts - wall) < 0.25 * wall, "RTP clock advances across the pause",
              f"ts {ts:.2f}s vs wall {wall:.2f}s")
    wall = rtp[-1][0] - rtp[0][0]
    ts = ((rtp[-1][2] - rtp[0][2]) & 0xFFFFFFFF) / 8000.0
    check(abs(ts - wall) < 0.1 * wall, "RTP clock runs at 8 kHz wall-clock rate",
          f"ts {ts:.2f}s vs wall {wall:.2f}s")
    sizes = {p[6] for p in rtp}
    check(sizes <= {160}, "every packet is 20 ms of 8 kHz G.711", str(sorted(sizes)[:5]))

# ---- FreeSWITCH side
m = re.search(r"RTP fork stream\[0\] .* closing: (\d+) packets sent, (\d+) send failures", fslog)
check(m is not None, "fork logged its close summary")
if m:
    check(int(m.group(2)) == 0, "no RTP send failures", m.group(0))

print(f"\n{'PASS' if fails == 0 else 'FAIL'}: {fails} failed check(s)")
sys.exit(1 if fails else 0)
