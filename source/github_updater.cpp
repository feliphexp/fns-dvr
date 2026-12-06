#include "github_updater.hpp"
#include "sys_utils.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <curl/curl.h>
#include <sys/stat.h>

namespace github_updater {

namespace {

std::size_t writeToStringCb(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    std::size_t total = size * nmemb;
    if (out->size() + total > 512 * 1024) return 0;
    out->append(ptr, total);
    return total;
}

std::size_t writeToFileCb(void* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    FILE* fp = static_cast<FILE*>(userdata);
    if (!fp) return 0;
    return std::fwrite(ptr, size, nmemb, fp);
}

struct DownloadProgressCtx {
    const std::function<void(int, int64_t, int64_t)>* cb = nullptr;
    const std::atomic<bool>* cancelFlag = nullptr;
    int lastPercent = -1;
};

int xferInfoCb(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<DownloadProgressCtx*>(clientp);
    if (!ctx) return 0;
    if (ctx->cancelFlag && ctx->cancelFlag->load()) return 1; // abort transfer

    if (ctx->cb && *ctx->cb) {
        int pct = 0;
        if (dltotal > 0) {
            pct = static_cast<int>((dlnow * 100) / dltotal);
            if (pct > 100) pct = 100;
        }
        if (pct != ctx->lastPercent || dltotal <= 0) {
            ctx->lastPercent = pct;
            (*ctx->cb)(pct, static_cast<int64_t>(dlnow), static_cast<int64_t>(dltotal));
        }
    }
    return 0;
}

// Lightweight JSON string value extractor for "key": "value"
bool extractJsonString(const std::string& json,
                       const std::string& key,
                       std::string& outVal,
                       std::size_t startPos = 0,
                       std::size_t* nextPos = nullptr) {
    std::string pattern = "\"" + key + "\"";
    std::size_t pos = startPos;

    while (pos < json.size()) {
        std::size_t k = json.find(pattern, pos);
        if (k == std::string::npos) return false;
        std::size_t p = k + pattern.size();
        while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
        if (p >= json.size() || json[p] != ':') {
            pos = k + 1;
            continue;
        }
        ++p;
        while (p < json.size() && std::isspace(static_cast<unsigned char>(json[p]))) ++p;
        if (p >= json.size() || json[p] != '"') {
            pos = p;
            continue;
        }
        ++p; // past opening quote
        std::string val;
        while (p < json.size()) {
            char c = json[p++];
            if (c == '\\' && p < json.size()) {
                char esc = json[p++];
                switch (esc) {
                    case '"':  val.push_back('"'); break;
                    case '\\': val.push_back('\\'); break;
                    case '/':  val.push_back('/'); break;
                    case 'n':  val.push_back('\n'); break;
                    case 'r':  val.push_back('\r'); break;
                    case 't':  val.push_back('\t'); break;
                    default:   val.push_back(esc); break;
                }
            } else if (c == '"') {
                outVal = val;
                if (nextPos) *nextPos = p;
                return true;
            } else {
                val.push_back(c);
            }
        }
        return false;
    }
    return false;
}

void parseVersionTuple(const std::string& v, int out[3]) {
    out[0] = out[1] = out[2] = 0;
    std::size_t i = 0;
    while (i < v.size() && !std::isdigit(static_cast<unsigned char>(v[i]))) ++i;
    for (int part = 0; part < 3 && i < v.size(); ++part) {
        int num = 0;
        while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) {
            num = num * 10 + (v[i] - '0');
            ++i;
        }
        out[part] = num;
        if (i < v.size() && v[i] == '.') ++i;
        else break;
    }
}

bool endsWithIgnoreCase(const std::string& str, const std::string& suffix) {
    if (str.size() < suffix.size()) return false;
    std::size_t off = str.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(str[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool validateNroFile(const std::string& path, std::string& outErr) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) {
        outErr = "Arquivo baixado nao encontrado.";
        return false;
    }
    if (st.st_size < 512 * 1024) {
        outErr = "Arquivo baixado muito pequeno (possivel erro HTTP).";
        return false;
    }
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        outErr = "Falha ao abrir arquivo baixado para verificacao.";
        return false;
    }
    unsigned char hdr[24] = {};
    std::size_t n = std::fread(hdr, 1, sizeof(hdr), fp);
    std::fclose(fp);

    if (n < 20 || std::memcmp(hdr + 0x10, "NRO0", 4) != 0) {
        outErr = "Cabecalho NRO0 invalido no arquivo da release.";
        return false;
    }
    return true;
}

} // namespace

std::string normalizeRepo(const std::string& raw) {
    std::string s = raw;
    // Trim whitespace
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();

    const std::string ghHttps = "https://github.com/";
    const std::string ghHttp  = "http://github.com/";
    const std::string ghBare  = "github.com/";
    if (s.rfind(ghHttps, 0) == 0) s = s.substr(ghHttps.size());
    else if (s.rfind(ghHttp, 0) == 0) s = s.substr(ghHttp.size());
    else if (s.rfind(ghBare, 0) == 0) s = s.substr(ghBare.size());

    if (endsWithIgnoreCase(s, ".git")) {
        s = s.substr(0, s.size() - 4);
    }
    while (!s.empty() && s.back() == '/') s.pop_back();

    // Must be "owner/repo"
    std::size_t slash = s.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= s.size()) {
        return "";
    }
    // Strip any trailing /releases/... path
    std::size_t secondSlash = s.find('/', slash + 1);
    if (secondSlash != std::string::npos) {
        s = s.substr(0, secondSlash);
    }
    return s;
}

int compareVersions(const std::string& a, const std::string& b) {
    int va[3], vb[3];
    parseVersionTuple(a, va);
    parseVersionTuple(b, vb);
    for (int i = 0; i < 3; ++i) {
        if (va[i] != vb[i]) return (va[i] > vb[i]) ? 1 : -1;
    }
    return 0;
}

ReleaseInfo checkLatestRelease(const std::string& ownerRepo,
                               const std::string& currentVersion) {
    ReleaseInfo info;
    std::string repo = normalizeRepo(ownerRepo);
    if (repo.empty()) {
        info.errorMessage = "Repositorio GitHub nao configurado (ex: usuario/fns-dvr).";
        return info;
    }

    std::string apiUrl = "https://api.github.com/repos/" + repo + "/releases/latest";
    sys_utils::logMsg("UPD", "Verificando release: %s", apiUrl.c_str());

    CURL* curl = curl_easy_init();
    if (!curl) {
        info.errorMessage = "curl_easy_init falhou";
        return info;
    }

    std::string json;
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
    headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");

    std::string ua = std::string("FNS-DVR/") + currentVersion;
    curl_easy_setopt(curl, CURLOPT_URL, apiUrl.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, ua.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToStringCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &json);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    long httpCode = 0;
    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    } else {
        info.errorMessage = std::string("Erro ao consultar GitHub: ") + curl_easy_strerror(res);
        sys_utils::logMsg("UPD", "%s", info.errorMessage.c_str());
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) return info;

    if (httpCode == 404) {
        info.errorMessage = "Nenhuma release publicada em " + repo;
        return info;
    }
    if (httpCode != 200) {
        info.errorMessage = "GitHub retornou HTTP " + std::to_string(httpCode);
        return info;
    }

    if (!extractJsonString(json, "tag_name", info.latestVersion) || info.latestVersion.empty()) {
        info.errorMessage = "Resposta da release sem tag_name.";
        return info;
    }
    extractJsonString(json, "name", info.releaseName);

    // Search all browser_download_url entries for a .nro asset (preferring fns-dvr.nro)
    std::size_t scanPos = 0;
    std::string firstNro;
    std::string preferredNro;
    std::string url;
    while (extractJsonString(json, "browser_download_url", url, scanPos, &scanPos)) {
        if (endsWithIgnoreCase(url, ".nro")) {
            if (firstNro.empty()) firstNro = url;
            if (url.find("fns-dvr") != std::string::npos || url.find("FNS") != std::string::npos) {
                preferredNro = url;
            }
        }
    }
    info.downloadUrl = !preferredNro.empty() ? preferredNro : firstNro;
    info.ok = true;
    info.updateAvailable = !info.downloadUrl.empty() &&
                           (compareVersions(info.latestVersion, currentVersion) > 0);

    sys_utils::logMsg("UPD", "Release atual=%s ultima=%s update=%d url=%s",
                      currentVersion.c_str(), info.latestVersion.c_str(),
                      info.updateAvailable ? 1 : 0, info.downloadUrl.c_str());
    return info;
}

bool downloadAndInstall(const std::string& downloadUrl,
                        const std::string& targetNroPath,
                        std::string& outError,
                        const std::function<void(int percent, int64_t dlNow, int64_t dlTotal)>& progressCb,
                        const std::atomic<bool>* cancelFlag) {
    if (downloadUrl.empty() || targetNroPath.empty()) {
        outError = "URL de download invalida.";
        return false;
    }

    mkdir("sdmc:/switch", 0777);
    mkdir("sdmc:/switch/fns-dvr", 0777);

    std::string tmpPath = targetNroPath + ".tmp";
    std::string bakPath = targetNroPath + ".bak";
    std::remove(tmpPath.c_str());

    FILE* fp = std::fopen(tmpPath.c_str(), "wb");
    if (!fp) {
        outError = "Nao foi possivel criar arquivo temporario no SD.";
        return false;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        std::fclose(fp);
        std::remove(tmpPath.c_str());
        outError = "curl_easy_init falhou";
        return false;
    }

    DownloadProgressCtx progCtx;
    progCtx.cb = progressCb ? &progressCb : nullptr;
    progCtx.cancelFlag = cancelFlag;

    curl_easy_setopt(curl, CURLOPT_URL, downloadUrl.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "FNS-DVR-Updater/1.1");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeToFileCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 180L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferInfoCb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progCtx);

    long httpCode = 0;
    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    }
    curl_easy_cleanup(curl);
    std::fclose(fp);

    if (res != CURLE_OK) {
        std::remove(tmpPath.c_str());
        outError = std::string("Falha no download: ") + curl_easy_strerror(res);
        sys_utils::logMsg("UPD", "%s", outError.c_str());
        return false;
    }
    if (httpCode < 200 || httpCode >= 300) {
        std::remove(tmpPath.c_str());
        outError = "Download falhou com HTTP " + std::to_string(httpCode);
        sys_utils::logMsg("UPD", "%s", outError.c_str());
        return false;
    }

    if (!validateNroFile(tmpPath, outError)) {
        std::remove(tmpPath.c_str());
        sys_utils::logMsg("UPD", "Validacao NRO falhou: %s", outError.c_str());
        return false;
    }

    // Atomic-safe replace with backup rollback
    std::remove(bakPath.c_str());
    bool hadExisting = (std::rename(targetNroPath.c_str(), bakPath.c_str()) == 0);
    if (std::rename(tmpPath.c_str(), targetNroPath.c_str()) != 0) {
        if (hadExisting) {
            std::rename(bakPath.c_str(), targetNroPath.c_str());
        }
        std::remove(tmpPath.c_str());
        outError = "Falha ao substituir fns-dvr.nro no cartao SD.";
        return false;
    }
    std::remove(bakPath.c_str());
    sys_utils::logMsg("UPD", "Atualizacao instalada com sucesso em %s", targetNroPath.c_str());
    return true;
}

} // namespace github_updater
