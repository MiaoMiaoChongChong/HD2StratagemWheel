#include "stratagem_db.hpp"

#include <nlohmann/json.hpp>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <unordered_map>

namespace hd2 {

namespace {

std::string CurrentUtcIso8601() {
    std::time_t now = std::time(nullptr);
    std::tm utc{};
    gmtime_s(&utc, &now);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(buf);
}

std::string LowerAsciiImpl(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string SlugifyIdImpl(std::string_view name) {
    std::string out;
    bool prev_us = false;
    for (unsigned char c : name) {
        if (std::isalnum(c)) {
            out.push_back(static_cast<char>(std::tolower(c)));
            prev_us = false;
        } else if (!prev_us && !out.empty()) {
            out.push_back('_');
            prev_us = true;
        }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out;
}

std::string TrimAscii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return std::string(s);
}

std::string DecodeHtmlEntities(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '&') {
            const std::string_view rest = s.substr(i);
            if (rest.starts_with("&amp;")) { out.push_back('&'); i += 5; continue; }
            if (rest.starts_with("&quot;")) { out.push_back('"'); i += 6; continue; }
            if (rest.starts_with("&#039;")) { out.push_back('\''); i += 6; continue; }
            if (rest.starts_with("&#39;")) { out.push_back('\''); i += 5; continue; }
            if (rest.starts_with("&apos;")) { out.push_back('\''); i += 6; continue; }
            if (rest.starts_with("&lt;")) { out.push_back('<'); i += 4; continue; }
            if (rest.starts_with("&gt;")) { out.push_back('>'); i += 4; continue; }
            if (rest.starts_with("&nbsp;")) { out.push_back(' '); i += 6; continue; }
        }
        out.push_back(s[i]);
        ++i;
    }
    return out;
}

std::string NormalizeCooldown(std::string s) {
    s = TrimAscii(s);
    if (s.empty()) return s;
    bool has_digit = false;
    bool numeric_only = true;
    for (unsigned char c : s) {
        if (std::isdigit(c)) {
            has_digit = true;
        } else if (c != '.') {
            numeric_only = false;
            break;
        }
    }
    if (has_digit && numeric_only) {
        s.push_back('s');
    }
    return s;
}

std::string SafeJsonString(const nlohmann::json& j, const char* key, const char* fallback = "") {
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

int EntryRichnessScore(const StratagemEntry& e) {
    int s = 0;
    if (!e.category.empty()) s += 4;
    if (!e.cooldown.empty()) s += 2;
    if (!e.name_zh.empty()) s += 2;
    if (!e.wiki_image.empty()) s += 2;
    if (!e.name_en.empty()) s += 1;
    return s;
}

void MergeDuplicateEntry(StratagemEntry& dst, StratagemEntry&& incoming) {
    const int dst_score = EntryRichnessScore(dst);
    const int inc_score = EntryRichnessScore(incoming);
    const bool prefer_incoming =
        (inc_score > dst_score) ||
        (inc_score == dst_score && incoming.code.size() > dst.code.size());

    if (prefer_incoming) {
        if (incoming.name_zh.empty() && !dst.name_zh.empty()) incoming.name_zh = dst.name_zh;
        if (incoming.category.empty() && !dst.category.empty()) incoming.category = dst.category;
        if (incoming.cooldown.empty() && !dst.cooldown.empty()) incoming.cooldown = dst.cooldown;
        if (incoming.wiki_image.empty() && !dst.wiki_image.empty()) incoming.wiki_image = dst.wiki_image;
        if (incoming.name_en.empty() && !dst.name_en.empty()) incoming.name_en = dst.name_en;
        dst = std::move(incoming);
    } else {
        if (dst.name_zh.empty() && !incoming.name_zh.empty()) dst.name_zh = std::move(incoming.name_zh);
        if (dst.category.empty() && !incoming.category.empty()) dst.category = std::move(incoming.category);
        if (dst.cooldown.empty() && !incoming.cooldown.empty()) dst.cooldown = std::move(incoming.cooldown);
        if (dst.wiki_image.empty() && !incoming.wiki_image.empty()) dst.wiki_image = std::move(incoming.wiki_image);
        if (dst.name_en.empty() && !incoming.name_en.empty()) dst.name_en = std::move(incoming.name_en);
    }
}

// Built-in zh-CN dictionary so freshly synced Wiki entries retain official Chinese labels.
const std::unordered_map<std::string, std::string>& BuiltinZhNames() {
    static const std::unordered_map<std::string, std::string> kMap = {
        {"reinforce", "增援"},
        {"sos beacon", "S.O.S.求救信标"},
        {"resupply", "重新补给"},
        {"eagle rearm", "飞鹰 重新装填"},
        {"buzzard rearm", "秃鹫 重新装填"},
        {"call in super destroyer", "呼叫超级驱逐舰"},
        {"sssd delivery", "SSSD硬盘交付"},
        {"sssd delivery (short)", "SSSD硬盘交付（短码）"},
        {"prospecting drill", "地质勘探钻机"},
        {"aquifer drill", "含水层钻机"},
        {"activate e-711 extraction drill", "启动E-711开采钻机"},
        {"cargo container", "货运集装箱"},
        {"portable comms relay", "便携式通讯中继器"},
        {"link hellpods to destroyer", "连接绝地潜兵舱至驱逐舰"},
        {"super earth flag", "超级地球旗帜"},
        {"hellbomb", "地狱火炸弹"},
        {"upload data", "上传数据"},
        {"seismic probe", "地震探测器"},
        {"orbital illumination flare", "轨道照明弹"},
        {"seaf artillery", "超级地球武装部队大炮"},
        {"dark fluid vessel", "暗流体容器"},
        {"tectonic drill", "构造钻机"},
        {"hive breaker drill", "破巢钻机"},
        {"tactical video camera", "战术摄像机"},
        {"eagle strafing run", "飞鹰 机枪扫射"},
        {"eagle airstrike", "飞鹰 空袭"},
        {"eagle cluster bomb", "飞鹰 集束炸弹"},
        {"eagle napalm airstrike", "飞鹰 凝固汽油弹空袭"},
        {"eagle smoke strike", "飞鹰 烟雾打击"},
        {"eagle 110mm rocket pods", "飞鹰 110MM火箭巢"},
        {"eagle 500kg bomb", "飞鹰 500KG炸弹"},
        {"eagle gas airstrike", "飞鹰 毒气空袭"},
        {"eagle fly by", "飞鹰 低空通场"},
        {"buzzard mini-nuke strike", "秃鹫 迷你核打击"},
        {"buzzard napalm barrage", "秃鹫 凝固汽油弹火力网"},
        {"orbital gatling barrage", "轨道加特林火力网"},
        {"orbital airburst strike", "轨道空爆攻击"},
        {"orbital 120mm he barrage", "轨道120MM高爆弹火力网"},
        {"orbital 380mm he barrage", "轨道380MM高爆弹火力网"},
        {"orbital walking barrage", "轨道游走火力网"},
        {"orbital laser", "轨道激光炮"},
        {"orbital napalm barrage", "轨道凝固汽油弹火力网"},
        {"orbital railcannon strike", "轨道磁轨炮攻击"},
        {"orbital precision strike", "轨道精准打击"},
        {"orbital gas strike", "轨道毒气攻击"},
        {"orbital ems strike", "轨道电磁冲击波攻击"},
        {"orbital smoke strike", "轨道烟雾攻击"},
        {"orbital confetti", "轨道彩带礼炮"},
        {"mg-43 machine gun", "MG-43机枪"},
        {"mgx-42 bullet storm", "MGX-42 弹雨机枪"},
        {"apw-1 anti-materiel rifle", "APW-1反器材步枪"},
        {"amw-20 apex", "AMW-20 顶点"},
        {"m-105 stalwart", "M-105盟友"},
        {"eat-17 expendable anti-tank", "EAT-17消耗性反坦克武器"},
        {"gr-8 recoilless rifle", "GR-8无后坐力炮"},
        {"flam-40 flamethrower", "FLAM-40火焰喷射器"},
        {"b/flam-80 cremator", "B/FLAM-80 焚化者"},
        {"ac-8 autocannon", "AC-8机炮"},
        {"mg-206 heavy machine gun", "MG-206重机枪"},
        {"rl-77 airburst rocket launcher", "RL-77空爆火箭筒"},
        {"mls-4x commando", "MLS-4X突击兵"},
        {"rs-422 railgun", "RS-422磁轨炮"},
        {"faf-14 spear", "FAF-14飞矛"},
        {"sta-x3 w.a.s.p. launcher", "StA-X3黄蜂发射器"},
        {"arc-3 arc thrower", "ARC-3电弧发射器"},
        {"las-44 nova", "LAS-44 新星"},
        {"las-98 laser cannon", "LAS-98激光大炮"},
        {"las-99 quasar cannon", "LAS-99类星体大炮"},
        {"tx-41 sterilizer", "TX-41灭菌器"},
        {"40-k meltagun", "40-K热熔枪"},
        {"gl-21 grenade launcher", "GL-21 榴弹发射器"},
        {"gl-28 belt-fed grenade launcher", "GL-28 弹链榴弹发射器"},
        {"gl-52 de-escalator", "GL-52 镇暴榴弹发射器"},
        {"s-11 speargun", "S-11 鱼叉枪"},
        {"plas-45 epoch", "PLAS-45 纪元"},
        {"eat-700 expendable napalm", "EAT-700 消耗性凝固汽油弹"},
        {"eat-411 leveller", "EAT-411 平地者"},
        {"m-1000 maxigun", "M-1000 重型加特林"},
        {"cqc-1 one true flag", "唯一真旗"},
        {"cqc-9 defoliation tool", "CQC-9 除叶工具"},
        {"cqc-20 breaching hammer", "CQC-20 破门战锤"},
        {"bom-30 stone burner", "BOM-30 焚石者"},
        {"di-2 shield piercer", "DI-2 破盾者"},
        {"lift-850 jump pack", "LIFT-850喷射背包"},
        {"lift-860 hover pack", "悬浮背包"},
        {"hover pack", "悬浮背包"},
        {"lift-182 warp pack", "LIFT-182 跃迁背包"},
        {"b-1 supply pack", "B-1补给背包"},
        {"b/md c4 pack", "B/MD C4 炸药包"},
        {"ax/las-5 \"guard dog\" rover", "“护卫犬”漫游车"},
        {"ax/las-5 rover", "“护卫犬”漫游车"},
        {"sh-20 ballistic shield backpack", "SH-20防弹护盾背包"},
        {"sh-32 shield generator pack", "SH-32护盾生成包"},
        {"sh-51 directional shield", "SH-51定向护盾"},
        {"ax/ar-23 \"guard dog\"", "“护卫犬”"},
        {"ax/ar-23 guard dog", "“护卫犬”"},
        {"ax/tx-13 \"guard dog\" dog breath", "“护卫犬”腐息"},
        {"ax/tx-13 dog breath", "“护卫犬”腐息"},
        {"ax/arc-3 k-9", "“护卫犬”K-9"},
        {"ax/flam-75 hot dog", "“护卫犬”热狗"},
        {"b-100 portable hellbomb", "B-100便携式地狱火炸弹"},
        {"e/mg-101 hmg emplacement", "重机枪部署支架"},
        {"e/gl-21 grenadier battlement", "榴弹掩体阵地"},
        {"fx-12 shield generator relay", "护盾生成中继器"},
        {"a/arc-3 tesla tower", "特斯拉塔"},
        {"md-6 anti-personnel minefield", "反步兵雷区"},
        {"md-i4 incendiary mines", "燃烧地雷"},
        {"md-17 anti-tank mines", "反坦克地雷"},
        {"md-8 gas mines", "毒气地雷"},
        {"a/mg-43 machine gun sentry", "机枪哨戒炮"},
        {"a/g-16 gatling sentry", "加特林哨戒炮"},
        {"a/m-12 mortar sentry", "迫击炮哨戒炮"},
        {"a/ac-8 autocannon sentry", "自动哨戒炮"},
        {"a/mls-4x rocket sentry", "火箭哨戒炮"},
        {"a/m-23 ems mortar sentry", "电磁冲击波迫击炮哨戒炮"},
        {"a/flam-40 flame sentry", "火焰哨戒炮"},
        {"a/las-98 laser sentry", "激光哨戒炮"},
        {"a/gm-17 gas mortar sentry", "毒气迫击炮哨戒炮"},
        {"ms-11 solo silo", "MS-11 独狼导弹井"},
        {"e/at-12 anti-tank emplacement", "反坦克炮台"},
        {"exo-45 patriot exosuit", "EXO-45爱国者外骨骼装甲"},
        {"exo-49 emancipator exosuit", "EXO-49解放者外骨骼装甲"},
        {"exo-51 lumberer exosuit", "EXO-51 伐木工外骨骼装甲"},
        {"exo-55 breakthrough exosuit", "EXO-55 突破者外骨骼装甲"},
        {"m-102 fast recon vehicle", "M-102 机枪快速侦察车"},
        {"m-102 gunner frv", "M-102 机枪快速侦察车"},
        {"m-103 supply frv", "M-103 补给快速侦察车"},
        {"m-104 incinerator frv", "M-104 火焰快速侦察车"},
        {"td-110 maelstrom", "TD-110 漩涡坦克"},
        {"td-220 bastion mk xvi", "TD-220 堡垒坦克"},
    };
    return kMap;
}

const std::unordered_map<std::string, std::string>& BuiltinZhById() {
    static const std::unordered_map<std::string, std::string> kIdMap = []() {
        std::unordered_map<std::string, std::string> m;
        m.reserve(BuiltinZhNames().size() + 8);
        for (const auto& [k, v] : BuiltinZhNames()) {
            const std::string slug = SlugifyIdImpl(k);
            if (!slug.empty()) {
                m.emplace(slug, v);
            }
        }
        m.emplace("sssd_delivery_short", "SSSD硬盘交付（短码）");
        m.emplace("hover_pack", "悬浮背包");
        return m;
    }();
    return kIdMap;
}

std::string LookupBuiltinZh(std::string_view name_en, std::string_view id) {
    if (!name_en.empty()) {
        const auto& by_name = BuiltinZhNames();
        auto it = by_name.find(LowerAsciiImpl(name_en));
        if (it != by_name.end()) return it->second;
    }
    if (!id.empty()) {
        const auto& by_id = BuiltinZhById();
        auto it = by_id.find(LowerAsciiImpl(id));
        if (it != by_id.end()) return it->second;
    }
    return {};
}

bool ExtractFirstArrowInRange(std::string_view low, size_t start, size_t end,
                              Direction& out_dir, size_t& out_next_pos) {
    constexpr std::string_view kNeedleSpace = "stratagem arrow ";
    constexpr std::string_view kNeedleUnder = "stratagem_arrow_";
    size_t pos = start;
    while (pos < end) {
        const size_t hit1 = low.find(kNeedleSpace, pos);
        const size_t hit2 = low.find(kNeedleUnder, pos);
        size_t hit = std::string_view::npos;
        size_t needle_len = 0;
        if (hit1 != std::string_view::npos && hit1 < end) {
            hit = hit1;
            needle_len = kNeedleSpace.size();
        }
        if (hit2 != std::string_view::npos && hit2 < end &&
            (hit == std::string_view::npos || hit2 < hit)) {
            hit = hit2;
            needle_len = kNeedleUnder.size();
        }
        if (hit == std::string_view::npos) return false;

        const size_t dir_start = hit + needle_len;
        size_t dir_end = dir_start;
        while (dir_end < end && dir_end - dir_start < 10 &&
               std::isalpha(static_cast<unsigned char>(low[dir_end]))) {
            ++dir_end;
        }
        const std::string_view token = low.substr(dir_start, dir_end - dir_start);
        const bool boundary_ok =
            (dir_end == end) || !std::isalnum(static_cast<unsigned char>(low[dir_end]));
        if (boundary_ok) {
            if (token == "up") { out_dir = Direction::Up; out_next_pos = dir_end; return true; }
            if (token == "down") { out_dir = Direction::Down; out_next_pos = dir_end; return true; }
            if (token == "left") { out_dir = Direction::Left; out_next_pos = dir_end; return true; }
            if (token == "right") { out_dir = Direction::Right; out_next_pos = dir_end; return true; }
        }
        pos = dir_start;
    }
    return false;
}

}  // namespace

std::string StratagemDatabase::LowerAscii(std::string_view s) {
    return LowerAsciiImpl(s);
}

std::string StratagemDatabase::SlugifyId(std::string_view name) {
    return SlugifyIdImpl(name);
}

void StratagemDatabase::RebuildIndex() {
    id_to_index_.clear();
    id_to_index_.reserve(entries_.size());
    for (size_t i = 0; i < entries_.size(); ++i) {
        id_to_index_[entries_[i].id] = i;
    }
}

std::vector<Direction> StratagemDatabase::ParseWikiCodeHtml(std::string_view html) {
    std::vector<Direction> dirs;
    const std::string low = LowerAsciiImpl(html);

    // Prefer per-<img> tag parsing so attributes like alt=, title=, src=, srcset= inside the
    // same <img> element can never double-count the same arrow icon.
    if (low.find("<img") != std::string::npos) {
        size_t pos = 0;
        while (pos < low.size()) {
            const size_t tag_start = low.find("<img", pos);
            if (tag_start == std::string::npos) break;
            const size_t after = tag_start + 4;
            if (after < low.size() &&
                std::isalnum(static_cast<unsigned char>(low[after]))) {
                pos = after;
                continue;
            }
            const size_t tag_end_pos = low.find('>', after);
            const size_t tag_end = (tag_end_pos == std::string::npos) ? low.size() : tag_end_pos;
            Direction dir = Direction::Up;
            size_t dummy_next = 0;
            if (ExtractFirstArrowInRange(low, tag_start, tag_end, dir, dummy_next)) {
                dirs.push_back(dir);
            }
            pos = (tag_end_pos == std::string::npos) ? low.size() : (tag_end_pos + 1);
        }
        return dirs;
    }

    // Fallback for plain text / simplified HTML snippets without <img> tags.
    size_t pos = 0;
    while (pos < low.size()) {
        Direction dir = Direction::Up;
        size_t next_pos = pos;
        if (!ExtractFirstArrowInRange(low, pos, low.size(), dir, next_pos)) break;
        dirs.push_back(dir);
        pos = (next_pos > pos) ? next_pos : (pos + 1);
    }
    return dirs;
}

bool StratagemDatabase::LoadFromFile(const std::filesystem::path& path, std::string& err_out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        err_out = "Cannot open stratagems file: " + WideToUtf8(path.wstring());
        return false;
    }
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (!j.is_object() || !j.contains("stratagems") || !j["stratagems"].is_array()) {
            err_out = "Invalid stratagems.json structure";
            return false;
        }
        std::vector<StratagemEntry> loaded;
        std::unordered_map<std::string, size_t> loaded_index;
        loaded.reserve(j["stratagems"].size());
        loaded_index.reserve(j["stratagems"].size());

        for (const auto& item : j["stratagems"]) {
            if (!item.is_object()) continue;
            StratagemEntry e;
            e.id = SafeJsonString(item, "id");
            e.name_en = SafeJsonString(item, "name_en");
            e.name_zh = SafeJsonString(item, "name_zh");
            e.code = StringToCode(SafeJsonString(item, "code"));
            e.color = StringToColor(SafeJsonString(item, "color", "yellow"));
            e.category = SafeJsonString(item, "category");
            e.cooldown = SafeJsonString(item, "cooldown");
            e.wiki_image = SafeJsonString(item, "wiki_image");
            e.source = SafeJsonString(item, "source", "wiki");
            if (e.id.empty() && !e.name_en.empty()) e.id = SlugifyId(e.name_en);
            if (e.name_zh.empty()) {
                e.name_zh = LookupBuiltinZh(e.name_en, e.id);
            }
            if (e.id.empty() || e.code.size() < 2 || e.code.size() > 12) continue;

            auto dup = loaded_index.find(e.id);
            if (dup == loaded_index.end()) {
                loaded_index[e.id] = loaded.size();
                loaded.push_back(std::move(e));
            } else {
                MergeDuplicateEntry(loaded[dup->second], std::move(e));
            }
        }
        entries_ = std::move(loaded);
        synced_at_utc_ = SafeJsonString(j, "synced_at_utc");
        source_url_ = SafeJsonString(j, "source_url", "https://helldivers.wiki.gg/api.php");
        RebuildIndex();
        return true;
    } catch (const std::exception& ex) {
        err_out = std::string("JSON parse error: ") + ex.what();
        return false;
    }
}

bool StratagemDatabase::SaveToFile(const std::filesystem::path& path, std::string& err_out) const {
    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }

    nlohmann::json arr = nlohmann::json::array();
    for (const auto& e : entries_) {
        arr.push_back({
            {"id", e.id},
            {"name_en", e.name_en},
            {"name_zh", e.name_zh},
            {"code", CodeToString(e.code)},
            {"color", ColorToString(e.color)},
            {"category", e.category},
            {"cooldown", e.cooldown},
            {"wiki_image", e.wiki_image},
            {"source", e.source},
        });
    }
    nlohmann::json root = {
        {"schema_version", 1},
        {"synced_at_utc", synced_at_utc_},
        {"source_url", source_url_},
        {"stratagems", std::move(arr)},
    };

    const std::wstring tmp_w = path.wstring() + L".tmp";
    const std::filesystem::path tmp_path(tmp_w);
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            err_out = "Failed to open temp file for writing: " + WideToUtf8(path.wstring());
            return false;
        }
        const std::string dumped = root.dump(2);
        ofs.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
        ofs.flush();
        if (!ofs.good()) {
            err_out = "Failed writing stratagems file: " + WideToUtf8(path.wstring());
            ofs.close();
            DeleteFileW(tmp_w.c_str());
            return false;
        }
    }
    if (!MoveFileExW(tmp_w.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err_out = "Failed replacing stratagems file (" + WideToUtf8(path.wstring()) +
                  "), gle=" + std::to_string(GetLastError());
        DeleteFileW(tmp_w.c_str());
        return false;
    }
    return true;
}

const StratagemEntry* StratagemDatabase::FindById(std::string_view id) const {
    auto it = id_to_index_.find(std::string(id));
    if (it == id_to_index_.end() || it->second >= entries_.size()) return nullptr;
    return &entries_[it->second];
}

BidirectionalMatch StratagemDatabase::MatchHudSequence(const std::vector<Direction>& raw_code,
                                                       const std::vector<float>& arrow_scores,
                                                       StratagemColor observed_color,
                                                       float fuzzy_threshold) const {
    BidirectionalMatch out{};
    if (raw_code.size() < 2) return out;

    // 1. Exact sequence match (prefer matching border color if duplicates exist)
    const StratagemEntry* best_exact = nullptr;
    for (const auto& e : entries_) {
        if (e.code == raw_code) {
            if (!best_exact) {
                best_exact = &e;
            } else if (observed_color != StratagemColor::Unknown &&
                       e.color == observed_color && best_exact->color != observed_color) {
                best_exact = &e;
            }
        }
    }
    if (best_exact) {
        out.matched = true;
        out.fuzzy_repaired = false;
        out.entry = best_exact;
        return out;
    }

    // 2. Conservative Hamming-1 fuzzy repair ONLY if there is a clearly weak arrow
    //    and a UNIQUE database candidate differing solely at that weakest index.
    if (arrow_scores.size() == raw_code.size()) {
        int weak_idx = -1;
        float min_sc = 999.0f;
        for (size_t i = 0; i < arrow_scores.size(); ++i) {
            if (arrow_scores[i] < min_sc) {
                min_sc = arrow_scores[i];
                weak_idx = static_cast<int>(i);
            }
        }
        if (weak_idx >= 0 && min_sc < fuzzy_threshold) {
            std::vector<const StratagemEntry*> candidates;
            for (const auto& e : entries_) {
                if (e.code.size() != raw_code.size()) continue;
                int diffs = 0;
                int diff_pos = -1;
                for (size_t i = 0; i < raw_code.size(); ++i) {
                    if (e.code[i] != raw_code[i]) {
                        ++diffs;
                        diff_pos = static_cast<int>(i);
                    }
                }
                if (diffs == 1 && diff_pos == weak_idx) {
                    const bool dup = std::any_of(candidates.begin(), candidates.end(), [&](const StratagemEntry* c) {
                        return c->id == e.id && c->code == e.code;
                    });
                    if (!dup) candidates.push_back(&e);
                }
            }
            if (candidates.size() == 1) {
                out.matched = true;
                out.fuzzy_repaired = true;
                out.entry = candidates[0];
                out.repaired_index = weak_idx;
                return out;
            }
            if (candidates.size() > 1 && observed_color != StratagemColor::Unknown) {
                const StratagemEntry* color_hit = nullptr;
                int color_hits = 0;
                for (const auto* c : candidates) {
                    if (c->color == observed_color) {
                        color_hit = c;
                        ++color_hits;
                    }
                }
                if (color_hits == 1) {
                    out.matched = true;
                    out.fuzzy_repaired = true;
                    out.entry = color_hit;
                    out.repaired_index = weak_idx;
                    return out;
                }
            }
        }
    }

    return out;
}

BidirectionalMatch StratagemDatabase::MatchHudSlots(const std::vector<HudSlotObservation>& slots,
                                                    StratagemColor observed_color,
                                                    bool allow_fuzzy) const {
    BidirectionalMatch out{};
    const size_t len = slots.size();
    if (len < 3) return out;

    bool all_valid = true;
    std::vector<Direction> raw_code;
    std::vector<float> best_scores;
    raw_code.reserve(len);
    best_scores.reserve(len);
    for (const auto& s : slots) {
        if (!s.valid) {
            all_valid = false;
            raw_code.push_back(Direction::Up);
            best_scores.push_back(0.0f);
        } else {
            raw_code.push_back(s.best_dir);
            best_scores.push_back(s.dir_scores[static_cast<size_t>(s.best_dir)]);
        }
    }

    // 1. Exact sequence match if every slot has a valid direction.
    if (all_valid) {
        const StratagemEntry* best_exact = nullptr;
        for (const auto& e : entries_) {
            if (e.code == raw_code) {
                if (!best_exact) {
                    best_exact = &e;
                } else if (observed_color != StratagemColor::Unknown &&
                           e.color == observed_color && best_exact->color != observed_color) {
                    best_exact = &e;
                }
            }
        }
        if (best_exact) {
            out.matched = true;
            out.fuzzy_repaired = false;
            out.entry = best_exact;
            return out;
        }
    }

    if (!allow_fuzzy) return out;

    // 2. Soft-score recovery using continuous 4-direction NCC scores across all slots.
    //    Allows up to 1 strong-slot mismatch and up to 2 total slot mismatches (e.g. '就位' cross-fade
    //    overlapping slots 0-1), deduplicating identical codes and preferring observed border color.
    //    NEVER overwrites unmistakably crisp slots (prevents Cognitive Disruptor / Day-0 mis-repair!).
    struct Cand {
        const StratagemEntry* entry = nullptr;
        float total_score = -1e9f;
        int total_diffs = 0;
        int first_diff = -1;
    };
    std::vector<Cand> cands;
    for (const auto& e : entries_) {
        if (e.code.size() != len) continue;
        int strong_diffs = 0;
        int total_diffs = 0;
        int first_diff = -1;
        bool violates_crisp = false;
        float total_score = 0.0f;
        for (size_t i = 0; i < len; ++i) {
            const size_t d_i = static_cast<size_t>(e.code[i]);
            if (slots[i].valid) {
                total_score += slots[i].dir_scores[d_i];
                if (slots[i].best_dir != e.code[i]) {
                    if (slots[i].crisp) {
                        violates_crisp = true;
                        break;
                    }
                    ++total_diffs;
                    if (first_diff < 0) first_diff = static_cast<int>(i);
                    if (slots[i].strong) ++strong_diffs;
                }
            } else {
                ++total_diffs;
                if (first_diff < 0) first_diff = static_cast<int>(i);
            }
        }
        if (violates_crisp) continue;
        if (strong_diffs <= 1 && total_diffs <= 2) {
            // Merge duplicate code entries (preferring matching observed color) so duplicate wiki rows
            // don't artificially collapse the runner-up margin to 0.
            auto existing = std::find_if(cands.begin(), cands.end(), [&](const Cand& c) {
                return c.entry->code == e.code;
            });
            if (existing == cands.end()) {
                cands.push_back({&e, total_score, total_diffs, first_diff});
            } else if (observed_color != StratagemColor::Unknown &&
                       e.color == observed_color && existing->entry->color != observed_color) {
                existing->entry = &e;
            }
        }
    }

    if (cands.empty()) return out;

    // Slight tie-break bonus if icon border color matches the database category.
    auto rank_score = [&](const Cand& c) -> float {
        float s = c.total_score - 0.04f * static_cast<float>(c.total_diffs);
        if (observed_color != StratagemColor::Unknown && c.entry->color == observed_color) {
            s += 0.06f;
        }
        return s;
    };

    std::sort(cands.begin(), cands.end(), [&](const Cand& a, const Cand& b) {
        return rank_score(a) > rank_score(b);
    });

    const float best_avg = cands[0].total_score / static_cast<float>(len);
    const float margin = (cands.size() >= 2) ? (rank_score(cands[0]) - rank_score(cands[1])) : 0.0f;
    const bool accept = (cands.size() == 1)
                            ? (best_avg >= 0.62f)
                            : (best_avg >= 0.60f && margin >= 0.14f);
    if (accept) {
        out.matched = true;
        out.fuzzy_repaired = true;
        out.entry = cands[0].entry;
        out.repaired_index = cands[0].first_diff;
    }
    return out;
}

void StratagemDatabase::UpsertCustom(const StratagemEntry& entry) {
    if (entry.code.size() < 2) return;
    StratagemEntry copy = entry;
    if (copy.source != "hud_discovered") copy.source = "custom";
    if (copy.id.empty()) {
        copy.id = SlugifyId(copy.name_en);
    } else {
        // Only an explicit ID can edit a local entry. A Wiki ID is never an edit target.
        auto it = id_to_index_.find(copy.id);
        if (it != id_to_index_.end() && entries_[it->second].source != "wiki") {
            entries_[it->second] = std::move(copy);
            return;
        }
    }
    if (copy.id.empty() || id_to_index_.contains(copy.id)) {
        uint64_t h = 14695981039346656037ull;
        for (unsigned char c : copy.DisplayName()) {
            h ^= c;
            h *= 1099511628211ull;
        }
        char hex[16];
        std::snprintf(hex, sizeof(hex), "%08x", static_cast<unsigned int>((h >> 32) ^ (h & 0xFFFFFFFFull)));
        const std::string base = "custom_" + LowerAscii(CodeToString(copy.code)) + "_" + hex;
        copy.id = base;
        for (size_t suffix = 2; id_to_index_.contains(copy.id); ++suffix) {
            copy.id = base + "_" + std::to_string(suffix);
        }
    }
    id_to_index_[copy.id] = entries_.size();
    entries_.push_back(std::move(copy));
}

bool StratagemDatabase::DeleteCustom(std::string_view id) {
    auto it = std::remove_if(entries_.begin(), entries_.end(), [&](const StratagemEntry& e) {
        return e.id == id && e.source != "wiki";
    });
    if (it == entries_.end()) return false;
    entries_.erase(it, entries_.end());
    RebuildIndex();
    return true;
}

void StratagemDatabase::PreserveCustomEntriesFrom(const StratagemDatabase& other) {
    if (this == &other) return;
    // 1. Strip any pre-sync non-wiki entries from *this so deletions performed in `other`
    //    while the background Wiki sync was running are honored cleanly.
    entries_.erase(
        std::remove_if(entries_.begin(), entries_.end(),
                       [](const StratagemEntry& e) { return e.source != "wiki"; }),
        entries_.end());
    RebuildIndex();

    // 2. Re-apply all current non-wiki (custom / hud_discovered) entries from `other`,
    //    and preserve any user-populated Chinese names on wiki entries if *this lacks one.
    std::vector<const StratagemEntry*> collisions;
    for (const auto& oe : other.entries_) {
        if (oe.source == "wiki") {
            if (!oe.name_zh.empty()) {
                auto it = id_to_index_.find(oe.id);
                if (it != id_to_index_.end() && it->second < entries_.size() &&
                    entries_[it->second].name_zh.empty()) {
                    entries_[it->second].name_zh = oe.name_zh;
                }
            }
            continue;
        }
        if (id_to_index_.contains(oe.id)) {
            collisions.push_back(&oe);
        } else {
            id_to_index_[oe.id] = entries_.size();
            entries_.push_back(oe);
        }
    }
    // Reserve every existing local ID before assigning alternatives for new Wiki collisions.
    for (const auto* entry : collisions) UpsertCustom(*entry);
}

WikiSyncResult StratagemDatabase::MergeWikiCargoJson(const std::string& raw_json) {
    WikiSyncResult res{};
    try {
        nlohmann::json root = nlohmann::json::parse(raw_json);
        if (!root.is_object() || !root.contains("cargoquery") || !root["cargoquery"].is_array()) {
            res.error = "Unexpected Wiki API JSON (missing cargoquery array)";
            return res;
        }

        // Stage parsed rows into a temporary vector first so a partial/corrupt Wiki response
        // (< 20 rows) aborts cleanly WITHOUT mutating entries_.
        std::vector<StratagemEntry> staged;
        std::unordered_map<std::string, size_t> staged_by_id;
        staged.reserve(root["cargoquery"].size());
        staged_by_id.reserve(root["cargoquery"].size());

        int parsed_rows = 0;
        for (const auto& row : root["cargoquery"]) {
            if (!row.is_object() || !row.contains("title") || !row["title"].is_object()) continue;
            const auto& t = row["title"];

            std::string name_en = TrimAscii(DecodeHtmlEntities(SafeJsonString(t, "title")));
            if (name_en.empty()) {
                name_en = TrimAscii(DecodeHtmlEntities(SafeJsonString(t, "_pageName")));
            }
            const std::string code_html = SafeJsonString(t, "stratagem code");
            const auto code = ParseWikiCodeHtml(code_html);
            if (name_en.empty() || code.size() < 2 || code.size() > 12) continue;

            const std::string id = SlugifyId(name_en);
            if (id.empty()) continue;
            ++parsed_rows;

            const std::string category = TrimAscii(DecodeHtmlEntities(SafeJsonString(t, "stratagem type")));
            const std::string cat_low = LowerAscii(category);
            const std::string permit = LowerAscii(DecodeHtmlEntities(SafeJsonString(t, "permit type")));

            // Ship / Objective / Mission stratagems are always Yellow (even if Wiki mislabels
            // permit_type as Supply on SOS Beacon, drills, Dark Fluid Vessel, etc.).
            StratagemColor color = StratagemColor::Yellow;
            if (cat_low == "ship" || cat_low == "objective" || cat_low == "mission" ||
                permit.find("mission") != std::string::npos) {
                color = StratagemColor::Yellow;
            } else if (permit.find("offens") != std::string::npos ||
                       cat_low == "orbital" || cat_low == "eagle" || cat_low == "buzzard") {
                color = StratagemColor::Red;
            } else if (permit.find("defens") != std::string::npos ||
                       cat_low == "sentry" || cat_low == "emplacement") {
                color = StratagemColor::Green;
            } else if (permit.find("supply") != std::string::npos ||
                       cat_low == "support weapon" || cat_low == "backpack" ||
                       cat_low == "vehicle" || cat_low == "utility") {
                color = StratagemColor::Blue;
            }

            StratagemEntry fresh;
            fresh.id = id;
            fresh.name_en = std::move(name_en);
            fresh.code = code;
            fresh.color = color;
            fresh.category = category;
            fresh.cooldown = NormalizeCooldown(DecodeHtmlEntities(SafeJsonString(t, "base cooldown")));
            fresh.wiki_image = TrimAscii(DecodeHtmlEntities(SafeJsonString(t, "image")));
            fresh.source = "wiki";
            fresh.name_zh = LookupBuiltinZh(fresh.name_en, fresh.id);

            auto dup = staged_by_id.find(fresh.id);
            if (dup == staged_by_id.end()) {
                staged_by_id[fresh.id] = staged.size();
                staged.push_back(std::move(fresh));
            } else {
                MergeDuplicateEntry(staged[dup->second], std::move(fresh));
            }
        }

        if (parsed_rows < 20) {
            res.error = "Wiki returned suspiciously few stratagems (" + std::to_string(parsed_rows) +
                        "), aborted overwrite";
            return res;
        }

        // Deduplicate any pre-existing duplicate IDs in entries_ before merging.
        std::vector<StratagemEntry> deduped;
        std::unordered_map<std::string, size_t> index_by_id;
        deduped.reserve(entries_.size() + staged.size());
        index_by_id.reserve(entries_.size() + staged.size());
        for (auto& existing : entries_) {
            auto it = index_by_id.find(existing.id);
            if (it == index_by_id.end()) {
                index_by_id[existing.id] = deduped.size();
                deduped.push_back(std::move(existing));
            } else {
                MergeDuplicateEntry(deduped[it->second], std::move(existing));
            }
        }

        for (auto& fresh : staged) {
            auto existing_it = index_by_id.find(fresh.id);
            if (existing_it == index_by_id.end()) {
                index_by_id[fresh.id] = deduped.size();
                deduped.push_back(std::move(fresh));
                ++res.added_count;
            } else {
                auto& existing = deduped[existing_it->second];
                // Preserve user custom Chinese name / manual edits.
                if (!existing.name_zh.empty()) {
                    fresh.name_zh = existing.name_zh;
                }
                const bool changed = (existing.code != fresh.code) ||
                                     (existing.name_en != fresh.name_en) ||
                                     (existing.name_zh != fresh.name_zh) ||
                                     (existing.color != fresh.color) ||
                                     (existing.category != fresh.category) ||
                                     (existing.cooldown != fresh.cooldown) ||
                                     (existing.wiki_image != fresh.wiki_image);
                if (existing.source == "wiki") {
                    existing = std::move(fresh);
                    if (changed) ++res.updated_count;
                }
            }
        }

        entries_ = std::move(deduped);
        RebuildIndex();
        synced_at_utc_ = CurrentUtcIso8601();
        res.ok = true;
        res.total_count = static_cast<int>(entries_.size());
        res.synced_at_utc = synced_at_utc_;
        return res;
    } catch (const std::exception& ex) {
        res.error = std::string("Wiki JSON parse exception: ") + ex.what();
        return res;
    }
}

WikiSyncResult StratagemDatabase::SyncFromHelldiversWiki(const std::atomic<bool>* cancel_flag) {
    WikiSyncResult res{};

    auto is_cancelled = [&]() -> bool {
        return cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire);
    };
    if (is_cancelled()) {
        res.error = "Cancelled";
        return res;
    }

    struct WinHttpHandle {
        HINTERNET h = nullptr;
        ~WinHttpHandle() { if (h) WinHttpCloseHandle(h); }
        WinHttpHandle(const WinHttpHandle&) = delete;
        WinHttpHandle& operator=(const WinHttpHandle&) = delete;
        explicit WinHttpHandle(HINTERNET handle = nullptr) : h(handle) {}
    };

    WinHttpHandle session{WinHttpOpen(L"HD2StratagemWheel/1.0",
                                      WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (!session.h) {
        res.error = "WinHttpOpen failed, gle=" + std::to_string(GetLastError());
        return res;
    }
    WinHttpSetTimeouts(session.h, 8000, 8000, 10000, 15000);

    WinHttpHandle connect{WinHttpConnect(session.h, L"helldivers.wiki.gg", INTERNET_DEFAULT_HTTPS_PORT, 0)};
    if (!connect.h) {
        res.error = "WinHttpConnect failed, gle=" + std::to_string(GetLastError());
        return res;
    }

    if (is_cancelled()) {
        res.error = "Cancelled";
        return res;
    }

    const wchar_t* path =
        L"/api.php?action=cargoquery&tables=Stratagems"
        L"&fields=_pageName,title,image,permit_type,stratagem_code,stratagem_type,base_cooldown"
        L"&limit=500&format=json";
    WinHttpHandle request{WinHttpOpenRequest(connect.h, L"GET", path, nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             WINHTTP_FLAG_SECURE)};
    if (!request.h) {
        res.error = "WinHttpOpenRequest failed, gle=" + std::to_string(GetLastError());
        return res;
    }

#ifdef WINHTTP_OPTION_DECOMPRESSION
    DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
    WinHttpSetOption(request.h, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
#endif

    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        res.error = "WinHttp request failed, gle=" + std::to_string(GetLastError());
        return res;
    }

    if (is_cancelled()) {
        res.error = "Cancelled";
        return res;
    }

    DWORD status_code = 0;
    DWORD status_len = sizeof(status_code);
    if (!WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_len,
                             WINHTTP_NO_HEADER_INDEX)) {
        res.error = "WinHttpQueryHeaders failed, gle=" + std::to_string(GetLastError());
        return res;
    }
    if (status_code != 200) {
        res.error = "Wiki HTTP status " + std::to_string(status_code);
        return res;
    }

    std::string body;
    constexpr size_t kMaxBodyBytes = 4 * 1024 * 1024;
    for (;;) {
        if (is_cancelled()) {
            res.error = "Cancelled";
            return res;
        }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request.h, &avail)) {
            res.error = "WinHttpQueryDataAvailable failed, gle=" + std::to_string(GetLastError());
            return res;
        }
        if (avail == 0) break;
        if (body.size() + avail > kMaxBodyBytes) {
            res.error = "Wiki response exceeded 4MB safety limit";
            return res;
        }
        const size_t offset = body.size();
        body.resize(offset + avail);
        DWORD read = 0;
        if (!WinHttpReadData(request.h, body.data() + offset, avail, &read)) {
            res.error = "WinHttpReadData failed, gle=" + std::to_string(GetLastError());
            return res;
        }
        body.resize(offset + read);
        if (read == 0) break;
    }

    if (is_cancelled()) {
        res.error = "Cancelled";
        return res;
    }

    return MergeWikiCargoJson(body);
}

}  // namespace hd2
