#include "OversizeImages.h"
#include "common/JsonSafe.h"
#include <iostream>

using namespace std;
using namespace tc;

namespace startimpl {

OversizeImages::OversizeImages(int hourSec) {
    hourSec = max(1, min(3600, hourSec));
    hourMs_ = int64_t(hourSec) * 1000;
    firstWaitMs_ = max<int64_t>(1000, hourMs_ / 60);
    maxWaitMs_ = max<int64_t>(1000, hourMs_ / 6);
    dayMs_ = hourMs_ * 24;
    waitMs_ = firstWaitMs_;
}

bool OversizeImages::tooLarge(const SpoolRec& rec, size_t sent, size_t accepted) {
    return BatchPacker::isImage(rec) && rec.bytes > 0 && accepted > 0 && sent > accepted;
}

bool OversizeImages::filter(const SpoolRec& rec, int64_t now) {
    if (!BatchPacker::isImage(rec) || rec.bytes <= 0 || !pathRefused || rec.bytes < *pathRefused) return false;
    held.emplace(rec.seq, Held{rec, now, 0, false});
    return true;
}

bool OversizeImages::refuse(const SpoolRec& rec, int64_t now, int64_t taken, bool last) {
    if (taken > 0) pathTaken_ = taken;
    pathRefused = pathRefused ? min(*pathRefused, rec.bytes) : rec.bytes;
    held.emplace(rec.seq, Held{rec, now, 0, false});
    bool giveUp = last && lastTryRun_ < kLastTryRun && due(held.at(rec.seq), now);
    if (last) {
        lastTryAt_ = 0;
        if (lastTryRun_ < kLastTryRun) ++lastTryRun_;
    }
    if (takenSinceRefusal_) {
        for (auto& [seq, h] : held)
            if (h.rec.bytes >= rec.bytes && h.refusals < numeric_limits<unsigned>::max()) ++h.refusals;
        takenSinceRefusal_ = false;
    }
    if (refusedProbe_ && !last) waitMs_ = min(maxWaitMs_, waitMs_ * 2);
    refusedProbe_ = true;
    // Last tries can be of larger images: they do not put off the probe.
    if (!last) probeAt = now + waitMs_;
    return giveUp;
}

optional<uint64_t> OversizeImages::probe(int64_t now) const {
    auto best = held.end();
    for (auto it = held.begin(); now >= probeAt && it != held.end(); ++it) {
        if (due(it->second, now)) continue;
        if (best == held.end() || it->second.rec.bytes < best->second.rec.bytes ||
            (it->second.rec.bytes == best->second.rec.bytes && it->first < best->first)) best = it;
    }
    return best == held.end() ? lastTry(now) : optional<uint64_t>(best->first);
}

void OversizeImages::retry(int64_t now, bool last) { (last ? lastTryAt_ : probeAt) = now + waitMs_; }

void OversizeImages::takenRequest(int64_t bytes) {
    takenSinceRefusal_ = true;
    lastTryRun_ = 0;
    if (state_) state_->taken = max(state_->taken, bytes);
}

void OversizeImages::clamp(int64_t now) {
    if (!state_) return;
    state_->sinceMs = msgtime::clampStoredAt(state_->sinceMs, now);
    state_->lastMs = msgtime::clampStoredAt(state_->lastMs, now);
    state_->saidMs = msgtime::clampStoredAt(state_->saidMs, now);
}

optional<OversizeImages::Event> OversizeImages::takenImage(uint64_t seq, int64_t bytes, int64_t now, int64_t wall) {
    if (held.erase(seq)) {
        waitMs_ = firstWaitMs_;
        refusedProbe_ = false;
        probeAt = now;
        lastTryAt_ = 0;
        pathRefused.reset();
        for (auto& [s, h] : held) {
            h.notBefore = 0;
            pathRefused = pathRefused ? min(*pathRefused, h.rec.bytes) : h.rec.bytes;
        }
    }
    clamp(wall);
    if (bytes > 0 && state_ && (bytes >= state_->size ||
        (held.empty() && wall - state_->lastMs >= dayMs_))) {
        state_.reset();
        return Event{"note", "images are reaching the server again"};
    }
    return nullopt;
}

bool OversizeImages::due(const Held& h, int64_t now) const {
    return held.size() > kMaxWaiting || (h.refusals >= 5 && now - h.firstMs >= hourMs_);
}

optional<uint64_t> OversizeImages::lastTry(int64_t now) const {
    if (now < lastTryAt_ || lastTryRun_ >= kLastTryRun) return nullopt;
    auto best = held.end();
    for (auto it = held.begin(); it != held.end(); ++it) {
        if (!due(it->second, now) || now < it->second.notBefore) continue;
        if (best == held.end() || it->second.firstMs < best->second.firstMs ||
            (it->second.firstMs == best->second.firstMs && it->first < best->first)) best = it;
    }
    return best == held.end() ? nullopt : optional<uint64_t>(best->first);
}

string OversizeImages::sizeText(int64_t bytes) {
    char buf[64];
    double mb = (double)bytes / 1048576;
    snprintf(buf, sizeof(buf), mb < 0.1 ? "%.1f KB" : "%.1f MB", mb < 0.1 ? (double)bytes / 1024 : mb);
    return buf;
}

string OversizeImages::kept(bool fileKept, bool first) {
    if (!fileKept) return "";
    return string(first ? " They are kept in " : "; kept in ") +
        "spool/undelivered in the venue's log directory" + (first ? "" : " until the spool limit removes them");
}

optional<OversizeImages::Event> OversizeImages::gaveUp(uint64_t seq, int64_t taken, int64_t wall, bool fileKept) {
    auto it = held.find(seq);
    if (it == held.end()) return nullopt;
    int64_t size = it->second.rec.bytes;
    if (taken == 0) taken = pathTaken_;
    held.erase(it);
    clamp(wall);
    if (!state_) {
        state_ = State{size, taken, wall, wall, wall, 0};
        return Event{"alert", "images are not reaching the server: " + sizeText(size) +
            " is larger than the path accepts (largest request taken: " + sizeText(taken) +
            "); check the body limit of the proxy in front of it." + kept(fileKept, true)};
    }
    state_->size = min(state_->size, size);
    state_->taken = max(state_->taken, taken);
    state_->lastMs = wall;
    if (state_->count < (uint64_t(1) << 53)) ++state_->count;
    return nullopt;
}

optional<OversizeImages::Event> OversizeImages::dropped(uint64_t count, int64_t size, int64_t taken, int64_t wall) {
    if (!count) return nullopt;
    if (taken == 0) taken = pathTaken_;
    clamp(wall);
    if (!state_) {
        state_ = State{size, taken, wall, wall, wall, 0};
        return Event{"alert", "images are not reaching the server: " + sizeText(size) +
            " is larger than the path accepts (largest request taken: " + sizeText(taken) +
            "); check the body limit of the proxy in front of it. The spool limit is removing them before they are given up, so no file is kept"};
    }
    state_->size = min(state_->size, size);
    state_->taken = max(state_->taken, taken);
    state_->lastMs = wall;
    const uint64_t limit = uint64_t(1) << 53;
    state_->count += min(count, limit - state_->count);
    state_->lost += min(count, limit - state_->lost);
    return nullopt;
}

optional<OversizeImages::Event> OversizeImages::message(int64_t wall, bool fileKept) {
    clamp(wall);
    if (!state_ || !state_->count || wall - state_->saidMs < dayMs_) return nullopt;
    string text = to_string(state_->count) + " more images did not reach the server (larger than the path accepts)";
    if (!state_->lost) text += kept(fileKept, false);
    else if (state_->lost == state_->count) text += "; removed by the spool limit, no file is kept";
    else {
        text += "; " + to_string(state_->lost) + " of them were removed by the spool limit and are not kept";
        if (fileKept) text += ", the others are in spool/undelivered in the venue's log directory"
                               " until the spool limit removes them";
    }
    Event event{"note", std::move(text)};
    state_->count = state_->lost = 0;
    state_->saidMs = wall;
    return event;
}

OversizeImages::Dropped OversizeImages::prune(const records::RangeSet& done, uint64_t from) {
    Dropped removed;
    for (auto it = held.begin(); it != held.end();) {
        bool taken = done.contains(it->first);
        if (it->first < from || taken) {
            if (!taken) {
                removed.size = removed.count ? min(removed.size, it->second.rec.bytes) : it->second.rec.bytes;
                ++removed.count;
            }
            it = held.erase(it);
        } else ++it;
    }
    return removed;
}

Json OversizeImages::cursorJson() const {
    if (!state_) return Json();
    const auto& s = *state_;
    return {{"size", s.size}, {"taken", s.taken}, {"sinceMs", s.sinceMs},
            {"lastMs", s.lastMs}, {"count", s.count}, {"lost", s.lost}, {"saidMs", s.saidMs}};
}

void OversizeImages::load(const Json& j, int64_t now) {
    state_.reset();
    held.clear();
    pathRefused.reset();
    pathTaken_ = 0;
    waitMs_ = firstWaitMs_;
    probeAt = 0;
    takenSinceRefusal_ = refusedProbe_ = false;
    lastTryRun_ = kLastTryRun;
    lastTryAt_ = 0;
    // Bounds keep damaged integers out of time arithmetic.
    auto positive = [&](const char* key) {
        uint64_t n = jsafe::u64(j, key);
        return n > 0 && n <= (uint64_t(1) << 53);
    };
    for (const char* key : {"size", "taken", "sinceMs", "lastMs", "saidMs"})
        if (!positive(key)) return;
    if (!j.contains("count") || !j["count"].is_number_integer() ||
        jsafe::i64(j, "count", -1) < 0 || jsafe::u64(j, "count") > (uint64_t(1) << 53)) return;
    if (j.contains("lost") && (!j["lost"].is_number_integer() || jsafe::i64(j, "lost", -1) < 0 ||
        jsafe::u64(j, "lost") > jsafe::u64(j, "count"))) return;
    state_ = State{jsafe::i64(j, "size"), jsafe::i64(j, "taken"), jsafe::i64(j, "sinceMs"),
                   jsafe::i64(j, "lastMs"), jsafe::i64(j, "saidMs"), jsafe::u64(j, "count"), jsafe::u64(j, "lost")};
    if (state_->sinceMs > state_->lastMs || state_->sinceMs > state_->saidMs) {
        state_.reset();
        return;
    }
    clamp(now);
    pathRefused = state_->size;
    pathTaken_ = state_->taken;
    probeAt = 0;
}

bool cursorSaveSelftest();

int cmdOversizeSelftest(const vector<string>& args) {
    if (!args.empty()) { cerr << "usage: anchorbolt oversize-selftest" << endl; return 2; }
    int checks = 0, fails = 0;
    auto check = [&](bool ok, const string& what) {
        ++checks;
        if (!ok) { ++fails; cerr << "FAIL " << what << endl; }
    };
    auto checkText = [&](const optional<OversizeImages::Event>& event) {
        if (!event) return;
        string text = event->text;
        const string place = "spool/undelivered";
        for (size_t pos; (pos = text.find(place)) != string::npos;) text.erase(pos, place.size());
        check(text.find('/') == string::npos, "event has no venue path");
    };
    SpoolRec r; r.seq = 1; r.kind = "thumb"; r.bytes = 1572864;
    OversizeImages o(20);
    check(!o.filter(r, 0), "no limit before a refusal");
    o.takenRequest(); o.refuse(r, 0);
    check(o.held.at(1).refusals == 1 && !o.probe(999) && o.probe(1000) == 1, "first refusal and wait");
    for (uint64_t seq = 2; seq < 100; ++seq) { r.seq = seq; check(o.filter(r, 1), "filter without count cap"); }
    r.kind = "heartbeat"; check(!o.filter(r, 1), "JSON passes");
    r.kind = "image"; r.bytes = 0; check(!o.filter(r, 1), "omitted passes");
    r.bytes = 100; check(!o.filter(r, 1), "smaller passes");
    r = o.held.at(1).rec;
    o.refuse(r, 1000);
    check(o.held.at(1).refusals == 1 && o.waitMs() == 2000, "no accepted request, no counted refusal");
    for (int i = 0; i < 5; ++i) { o.takenRequest(); o.refuse(r, 3000 + i * 3000); }
    o.takenRequest();
    check(o.waitMs() == 20000 / 6 && !o.lastTry(19999) && o.lastTry(20001) == 1,
          "age and five refusals schedule a last try");
    check(o.refuse(r, 20001, 419430, true), "last try alone refused after a taken request permits give-up");
    auto ev = o.gaveUp(1, 419430, 100000, true);
    checkText(ev);
    check(ev && ev->kind == "alert" && ev->text == "images are not reaching the server: 1.5 MB is larger than the path accepts (largest request taken: 0.4 MB); check the body limit of the proxy in front of it. They are kept in spool/undelivered in the venue's log directory", "first alert text");
    check(!o.gaveUp(2, 419430, 100001, false), "later give-up quiet");
    check(!o.message(579999, false), "day has not passed");
    ev = o.message(580000, false);
    checkText(ev);
    check(ev && ev->text == "1 more images did not reach the server (larger than the path accepts)", "daily count");
    OversizeImages restored(20);
    restored.load(jsafe::parse(o.cursorJson().dump()), 580000);
    check(restored.cursorJson() == o.cursorJson() && restored.pathRefused == r.bytes && restored.probeAt == 0, "cursor round trip");
    restored.load(o.cursorJson(), 10);
    check(jsafe::i64(restored.cursorJson(), "saidMs") == 10 && !restored.message(10, false), "backward clock");
    for (const string bad : {"null", "[]", "{", "{\"size\":true}", "{\"size\":18446744073709551615}"}) {
        restored.load(jsafe::parse(bad), 580000);
        check(restored.cursorJson().is_null() && !restored.pathRefused, "damaged cursor");
    }
    o.retry(21000); o.retry(21000, true); check(!o.probe(21000), "other reply waits");
    o.takenRequest();
    ev = o.takenImage(3, r.bytes, 22000, 580001);
    checkText(ev);
    check(ev && ev->text == "images are reaching the server again" && o.cursorJson().is_null() && o.probe(22000) == 4, "recovery and immediate drain");
    check(o.waitMs() == 1000, "taken resets wait");
    for (uint64_t seq = 4; seq < 100; ++seq) o.takenImage(seq, r.bytes, 22000, 580001);
    check(o.held.empty() && !o.pathRefused, "drained clears limit");
    o.takenRequest(); o.refuse(r, 23000);
    ev = o.gaveUp(1, 1000, 590000, false);
    checkText(ev);
    check(ev && ev->kind == "alert" && ev->text.find("kept") == string::npos, "recurrence in memory keeps no file");
    check(OversizeImages::sizeText(1024) == "1.0 KB", "small size");
    check(!o.takenImage(500, 100, 24000, 1069999), "small image before day");
    check(o.takenImage(500, 100, 24000, 1070000).has_value(), "small image after quiet day");
    o.filter(r, 25000); records::RangeSet done; done.add(1);
    auto removed = o.prune(done, 1);
    check(o.held.empty() && !removed.count && !removed.size, "settled held removed without loss");
    o.filter(r, 25000); removed = o.prune({}, 2);
    check(o.held.empty() && removed.count == 1 && removed.size == r.bytes, "cap removed held");
    check(!OversizeImages::tooLarge(r, 2000, 0) && !OversizeImages::tooLarge(r, 2000, 2000) &&
          OversizeImages::tooLarge(r, 2000, 1999), "path judgement");
    r.bytes = 0;
    check(!OversizeImages::tooLarge(r, 2000, 1999), "omitted cannot be held");
    r.bytes = 1000; r.kind = "event";
    check(!OversizeImages::tooLarge(r, 2000, 1999), "non-image keeps its own retry");
    r.kind = "image";
    OversizeImages drops(20);
    check(!drops.dropped(0, 0, 0, 100000) && drops.cursorJson().is_null(), "no loss stays quiet");
    r.seq = 1; r.bytes = 1000;
    drops.takenRequest(); drops.refuse(r, 0, 419430);
    r.seq = 2; r.bytes = 2000000; drops.filter(r, 1);
    r.seq = 3; r.bytes = 1572864; drops.filter(r, 1);
    r.seq = 4; r.bytes = 1000; drops.filter(r, 1);
    r.seq = 5; r.bytes = 1572864; drops.filter(r, 1);
    done.clear(); done.add(1); done.add(5);
    removed = drops.prune(done, 4);
    check(removed.count == 2 && removed.size == 1572864 && drops.held.size() == 1 && drops.held.count(4),
          "prune counts only absent unsent images and their smallest size");
    ev = drops.dropped(removed.count, removed.size, 0, 100000);
    checkText(ev);
    check(ev && ev->kind == "alert" && ev->text == "images are not reaching the server: 1.5 MB is larger than the path accepts (largest request taken: 0.4 MB); check the body limit of the proxy in front of it. The spool limit is removing them before they are given up, so no file is kept",
          "first drop alert uses the refusal's measure");
    check(jsafe::u64(drops.cursorJson(), "count") == 0 && jsafe::u64(drops.cursorJson(), "lost") == 0,
          "first dropped batch starts the message period");
    check(!drops.dropped(2, 1572864, 419430, 100001) && jsafe::u64(drops.cursorJson(), "count") == 2 &&
          jsafe::u64(drops.cursorJson(), "lost") == 2 && jsafe::i64(drops.cursorJson(), "lastMs") == 100001,
          "more drops counted quietly");
    restored.load(jsafe::parse(drops.cursorJson().dump()), 100001);
    check(restored.cursorJson() == drops.cursorJson(), "lost count round trip");
    Json legacy = drops.cursorJson(); legacy.erase("lost");
    restored.load(legacy, 100001);
    check(jsafe::u64(restored.cursorJson(), "lost", 99) == 0 && jsafe::u64(restored.cursorJson(), "count") == 2,
          "old state has no lost images");
    check(!drops.gaveUp(4, 419430, 100002, true), "give-up after a drop does not alert");
    check(!drops.message(579999, true), "drop note waits a day");
    ev = drops.message(580000, true);
    checkText(ev);
    check(ev && ev->kind == "note" && ev->text == "3 more images did not reach the server (larger than the path accepts); 2 of them were removed by the spool limit and are not kept, the others are in spool/undelivered in the venue's log directory until the spool limit removes them",
          "mixed daily note");
    check(jsafe::u64(drops.cursorJson(), "count") == 0 && jsafe::u64(drops.cursorJson(), "lost") == 0 &&
          !drops.message(1060000, true), "daily note clears both counts");
    drops.dropped(3, 1572864, 419430, 580001);
    ev = drops.message(1060000, true);
    checkText(ev);
    check(ev && ev->text == "3 more images did not reach the server (larger than the path accepts); removed by the spool limit, no file is kept",
          "all lost daily note");
    drops.dropped(1, 1572864, 419430, 1060001);
    ev = drops.takenImage(100, 1572864, 1, 1060002);
    checkText(ev);
    check(ev && ev->text == "images are reaching the server again" && drops.cursorJson().is_null(),
          "recovery clears loss state");
    ev = drops.dropped(1, 1572864, 419430, 1060003);
    checkText(ev);
    check(ev && ev->kind == "alert", "drop after recovery alerts again");
    drops.filter(r, 1);
    drops.resetHeld();
    removed = drops.prune({}, r.seq + 1);
    check(!removed.count && !removed.size, "new identity clears held images without loss");
    OversizeImages memory(20);
    memory.takenRequest(); memory.refuse(r, 0, 419430);
    checkText(memory.gaveUp(r.seq, 419430, 100000, false));
    memory.dropped(1, r.bytes, 419430, 100001);
    memory.filter(r, 1); memory.gaveUp(r.seq, 419430, 100002, false);
    ev = memory.message(580000, false);
    checkText(ev);
    check(ev && ev->text == "2 more images did not reach the server (larger than the path accepts); 1 of them were removed by the spool limit and are not kept",
          "mixed memory note names no kept files");
    OversizeImages keptFirst(20);
    keptFirst.takenRequest(); keptFirst.refuse(r, 0, 419430);
    keptFirst.gaveUp(r.seq, 419430, 100000, true);
    check(!keptFirst.dropped(1, r.bytes, 419430, 100001), "drop after give-up does not alert");
    keptFirst.filter(r, 1); keptFirst.gaveUp(r.seq, 419430, 100002, true);
    ev = keptFirst.message(580000, true);
    checkText(ev);
    check(ev && ev->text == "2 more images did not reach the server (larger than the path accepts); 1 of them were removed by the spool limit and are not kept, the others are in spool/undelivered in the venue's log directory until the spool limit removes them",
          "mixed daily note after a give-up alert");
    keptFirst.filter(r, 2); keptFirst.gaveUp(r.seq, 419430, 580001, true);
    ev = keptFirst.message(1060000, true);
    checkText(ev);
    check(ev && ev->text == "1 more images did not reach the server (larger than the path accepts); kept in spool/undelivered in the venue's log directory until the spool limit removes them",
          "kept-only note after mixed counts reset");
    keptFirst.dropped(UINT64_MAX, r.bytes, 419430, 1060001);
    keptFirst.dropped(1, r.bytes, 419430, 1060002);
    check(jsafe::u64(keptFirst.cursorJson(), "count") == (uint64_t(1) << 53) &&
          jsafe::u64(keptFirst.cursorJson(), "lost") == (uint64_t(1) << 53), "drop counts saturate");
    keptFirst.dropped(1, r.bytes, 419430, 10);
    check(jsafe::i64(keptFirst.cursorJson(), "lastMs") == 10 && jsafe::i64(keptFirst.cursorJson(), "saidMs") == 10 &&
          !keptFirst.message(10, true), "drops clamp a backward clock");
    OversizeImages sizes;
    r.seq = 10; r.bytes = 2000;
    sizes.takenRequest(); sizes.refuse(r, 0);
    r.seq = 9; r.bytes = 3000; sizes.filter(r, 1);
    r.seq = 8; r.bytes = 1000;
    sizes.takenRequest(); sizes.refuse(r, 2);
    check(sizes.pathRefused == 1000 && sizes.probe(120002) == 8, "smallest held probes first");
    r.seq = 7; sizes.filter(r, 3);
    check(sizes.probe(120002) == 7, "equal sizes use lowest seq");
    r = sizes.held.at(10).rec;
    sizes.takenRequest(); sizes.refuse(r, 120002);
    check(sizes.held.at(7).refusals == 0 && sizes.held.at(8).refusals == 1 &&
          sizes.held.at(9).refusals == 2, "refusals count only images at least as large");
    sizes.takenImage(7, 1000, 120003, 1000000);
    check(sizes.waitMs() == 60000 && sizes.probe(120003) == 8, "successful probe resets production wait");
    for (int i = 0; i < 10; ++i) { sizes.takenRequest(); sizes.refuse(r, 120004 + i); }
    check(sizes.waitMs() == 600000, "production probe cap");
    sizes.gaveUp(8, 900, 1000000, false);
    Json valid = sizes.cursorJson();
    for (const char* key : {"size", "taken", "sinceMs", "lastMs", "saidMs", "count", "lost"}) {
        for (const Json value : {Json(), Json(false), Json("bad"), Json::array(), Json(-1), Json(1.5), Json(UINT64_MAX)}) {
            Json damaged = valid;
            damaged[key] = value;
            restored.load(damaged, 1000000);
            check(restored.cursorJson().is_null(), string("damaged state field ") + key);
        }
    }
    Json damaged = valid; damaged["lost"] = 1;
    restored.load(damaged, 1000000);
    check(restored.cursorJson().is_null(), "lost cannot exceed the count");
    restored.load(valid, 1000000);
    check(!restored.message(1000000 + 86400000, false), "no repeat without new give-ups");
    r.seq = 100; r.bytes = 1000;
    restored.filter(r, 0);
    check(!restored.gaveUp(100, 900, 1000001, false), "restored state does not alert again");
    check(!restored.message(1000002, true), "restored state retains event time");
    ev = restored.message(1480000, true);
    checkText(ev);
    check(ev && ev->text == "1 more images did not reach the server (larger than the path accepts); kept in spool/undelivered in the venue's log directory until the spool limit removes them", "daily location text");
    OversizeImages measure;
    measure.takenRequest(900);
    measure.refuse(r, 0, 900);
    measure.gaveUp(r.seq, 0, 1000000, false);
    check(jsafe::i64(measure.cursorJson(), "taken") == 900, "give-up keeps the refusal's measure after a path reset");
    OversizeImages last(20);
    r.seq = 9; r.bytes = 2000;
    last.takenRequest(); last.refuse(r, 0);
    r.seq = 2; last.filter(r, 1);
    r.seq = 3; last.filter(r, 1);
    for (int i = 1; i <= 5; ++i) { last.takenRequest(); last.refuse(last.held.at(9).rec, i * 2000); }
    last.takenRequest();
    check(last.lastTry(20001) == 9 && last.probe(20001) == 9, "oldest due goes first, before smaller seqs");
    last.probeAt = 1000000;
    check(last.probe(20001) == 9, "a last try does not wait for the probe time");
    last.retry(20001, true);
    check(!last.lastTry(20002) && last.lastTry(20001 + last.waitMs()) == 9 && last.held.size() == 3,
          "last try without 413 stays held until the probe wait");
    const int64_t wait = last.waitMs();
    check(last.refuse(last.held.at(9).rec, 25000, 1000, true) && last.waitMs() == wait,
          "last try alone permits give-up and leaves the probe wait");
    last.gaveUp(9, 1000, 100000, false);
    check(last.lastTry(25000) == 2, "the next due image follows at once, lowest seq first");
    check(last.refuse(last.held.at(2).rec, 25001, 1000, true), "filtered image gets its own last try");
    last.gaveUp(2, 1000, 100001, false);
    check(last.held.count(3) == 1, "other due images are not given up together");
    OversizeImages run(20);
    r.bytes = 2000;
    r.seq = 1;
    run.takenRequest(); run.refuse(r, 0);
    for (r.seq = 2; r.seq <= 40; ++r.seq) run.filter(r, 1);
    for (int i = 1; i <= 5; ++i) { run.takenRequest(); run.refuse(run.held.at(1).rec, i * 2000); }
    auto giveUpAll = [&](int64_t now) {
        int n = 0;
        while (auto seq = run.lastTry(now)) {
            if (!run.refuse(run.held.at(*seq).rec, now, 1000, true)) break;
            run.gaveUp(*seq, 1000, 100000, false);
            ++n;
        }
        return n;
    };
    check(giveUpAll(30000) == 16, "sixteen last tries follow one taken request");
    size_t before = run.held.size();
    check(giveUpAll(31000) == 0 && run.held.size() == before, "a run ends without a taken request");
    run.takenRequest();
    check(giveUpAll(32000) == 16 && run.held.size() == before - 16, "a taken request allows sixteen more");
    r.seq = 3;
    r.bytes = 2000;
    for (int i = 0; i < 16; ++i) last.refuse(last.held.at(3).rec, 26000, 1000, true);

    for (int64_t now = 3600000; now <= 12 * 3600000; now += 3600000)
        check(!last.refuse(r, now, 1000, true) && !last.lastTry(now) && last.held.size() == 1,
              "already due image stays held through hours of refusals");

    OversizeImages mixed(20);
    r.seq = 1; r.bytes = 1000;
    mixed.takenRequest(); mixed.refuse(r, 0);
    r.bytes = 2000;
    for (r.seq = 2; r.seq <= 4; ++r.seq) mixed.filter(r, 1);
    for (int i = 1; i <= 5; ++i) { mixed.takenRequest(); mixed.refuse(mixed.held.at(1).rec, i * 2000); }
    mixed.takenRequest();
    mixed.held.erase(1);
    r.seq = 5; r.bytes = 1000;
    mixed.filter(r, 20000);
    const int64_t due = mixed.probeAt;
    check(due > 10000 && mixed.lastTry(20001) == 2, "a due image has its last try");
    mixed.refuse(mixed.held.at(2).rec, 20002, 1000, true);
    check(mixed.probeAt == due && mixed.probe(max<int64_t>(due, 20002)) == 5,
          "last tries of larger images do not put off the probe of a smaller one");
    mixed.probeAt = 1000000;
    mixed.held.at(2).notBefore = 50000;
    check(mixed.lastTry(20003) == 3 && mixed.lastTry(50000) == 2, "an image whose file cannot be moved does not hold back the others");

    OversizeImages young(20);
    young.takenRequest(); young.refuse(r, 0);
    young.takenRequest();
    check(!young.lastTry(20000) && !young.refuse(r, 20000, 1000, true), "one hour alone is not enough");

    OversizeImages blocked;
    r.seq = 1;
    blocked.takenRequest(); blocked.refuse(r, 0, 1000);
    r.seq = 2; blocked.filter(r, 1);
    for (int64_t now = 60000; now <= 12 * 3600000; now += 60000) {
        check(!blocked.refuse(r, now, 1000, true) && !blocked.lastTry(now),
              "hours of refused requests never permit give-up");
    }
    check(blocked.held.size() == 2 && blocked.held.at(1).refusals == 1 &&
          blocked.held.at(2).refusals == 0 && blocked.cursorJson().is_null(), "all-refused path retains every image");

    OversizeImages waiting;
    r.seq = 10; r.bytes = 2000;
    waiting.takenRequest(); waiting.refuse(r, 0, 1000);
    for (r.seq = 1; r.seq <= OversizeImages::kMaxWaiting; ++r.seq) waiting.filter(r, 1);
    waiting.takenRequest();
    check(waiting.held.size() == OversizeImages::kMaxWaiting && !waiting.lastTry(2),
          "1024 young images wait");
    r.seq = OversizeImages::kMaxWaiting + 1; waiting.filter(r, 1);
    check(waiting.lastTry(2) == 10 && waiting.probe(2) == 10,
          "one excess image makes the oldest due at once");
    waiting.held.at(10).notBefore = 100;
    check(waiting.lastTry(2) == 1 && waiting.lastTry(100) == 10,
          "excess skips notBefore and breaks age ties by seq");
    waiting.held.at(10).notBefore = 0;
    waiting.retry(2, true);
    check(waiting.refuse(waiting.held.at(10).rec, 2, 1000, true), "young excess refusal permits give-up");
    checkText(waiting.gaveUp(10, 1000, 100000, true));
    check(waiting.held.size() == OversizeImages::kMaxWaiting && !waiting.lastTry(2),
          "only the excess gets a last try");
    r.seq = OversizeImages::kMaxWaiting + 2; waiting.filter(r, 3);
    check(waiting.lastTry(3) == 1, "excess can be accepted");
    waiting.retry(3, true);
    waiting.takenRequest();
    checkText(waiting.takenImage(1, r.bytes, 3, 100001));
    check(!waiting.lastTry(3) && waiting.probe(3) == 2, "accepted excess starts ordinary drain");
    while (auto seq = waiting.probe(3)) {
        waiting.takenRequest();
        waiting.takenImage(*seq, r.bytes, 3, 100001);
    }
    check(waiting.held.empty() && !waiting.pathRefused, "accepted images drain the waiting set");

    OversizeImages excess;
    r.seq = 1;
    excess.takenRequest(); excess.refuse(r, 0, 1000);
    for (r.seq = 2; r.seq <= OversizeImages::kMaxWaiting + 40; ++r.seq) excess.filter(r, 1);
    auto giveUpExcess = [&]() {
        int n = 0;
        while (auto seq = excess.lastTry(2)) {
            excess.retry(2, true);
            if (!excess.refuse(excess.held.at(*seq).rec, 2, 1000, true)) break;
            checkText(excess.gaveUp(*seq, 1000, 100000, false));
            ++n;
        }
        return n;
    };
    check(giveUpExcess() == 16 && giveUpExcess() == 0, "excess run stops at sixteen");
    excess.takenRequest();
    check(giveUpExcess() == 16 && giveUpExcess() == 0, "next taken request permits sixteen excess tries");
    excess.takenRequest();
    check(giveUpExcess() == 8 && excess.held.size() == OversizeImages::kMaxWaiting && !excess.lastTry(2),
          "final excess run stops at the waiting limit");

    OversizeImages traffic;
    RecordOrder trafficOrder;
    size_t peakHeld = 0;
    uint64_t arrivals = 0, givenUp = 0;
    int maxRun = 0;
    bool simulationOk = true;
    traffic.pathRefused = r.bytes;
    for (int64_t now = 200; now <= 2 * 3600000; now += 200) {
        r.seq = ++arrivals;
        traffic.filter(r, now);
        peakHeld = max(peakHeld, traffic.held.size());
        if (now % 3000) continue;
        traffic.takenRequest(1000);
        int trafficBudget = 50, runCount = 0;
        // Reserve alternating turns for logs and ordinary backlog.
        for (;;) {
            auto seq = traffic.probe(now);
            auto turn = trafficOrder.next(false, trafficBudget, true, true, seq.has_value());
            if (turn == RecordOrder::None) break;
            if (turn != RecordOrder::Image) continue;
            bool lastTry = traffic.lastTry(now) == seq;
            traffic.retry(now, lastTry);
            bool giveUp = traffic.refuse(traffic.held.at(*seq).rec, now, 1000, lastTry);
            if (lastTry) ++runCount;
            if (giveUp) {
                traffic.gaveUp(*seq, 1000, 100000 + now, false);
                ++givenUp;
            }
        }
        maxRun = max(maxRun, runCount);
        simulationOk = simulationOk && traffic.held.size() <= OversizeImages::kMaxWaiting && runCount <= 16;
    }
    check(simulationOk && arrivals == 36000 && givenUp + traffic.held.size() == arrivals &&
          peakHeld <= OversizeImages::kMaxWaiting + 15, "two hours at five images per second stay bounded");
    cout << "oversize simulation: peak " << peakHeld << ", held " << traffic.held.size()
         << ", given up " << givenUp << ", largest run " << maxRun << endl;

    RecordOrder order;
    int budget = 6;
    check(order.next(true, budget, true, true, true) == RecordOrder::None && budget == 6,
          "live-only sends no held images or backlog");
    for (auto expected : {RecordOrder::Image, RecordOrder::Logs, RecordOrder::Backlog, RecordOrder::Logs,
                          RecordOrder::Image, RecordOrder::Logs, RecordOrder::Backlog, RecordOrder::Logs,
                          RecordOrder::Image, RecordOrder::Logs, RecordOrder::Backlog})
        check(order.next(false, budget, true, true, true) == expected, "held images alternate with backlog and logs");
    check(budget == 0 && order.next(false, budget, true, true, true) == RecordOrder::None,
          "probe, last try and drain each consume backlog budget");
    order.skipLive = true;
    check(!order.takeLive() && order.takeLive(), "live 507 skips live exactly once");
    budget = 2;
    check(order.next(false, budget, false, false, true) == RecordOrder::Image &&
          order.next(false, budget, false, false, true) == RecordOrder::Image && budget == 0,
          "drain proceeds when ordinary backlog is empty");
    budget = 1;
    check(order.next(false, budget, false, false, false) == RecordOrder::None && budget == 1,
          "empty lanes preserve budget");
    check(cursorSaveSelftest(), "cursor saves only changes and retries failures");
    cout << "oversize-selftest: " << checks - fails << "/" << checks << " checks passed" << endl;
    return fails ? 1 : 0;
}

} // namespace startimpl
