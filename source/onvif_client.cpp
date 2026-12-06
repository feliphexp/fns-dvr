#include "onvif_client.hpp"
#include "intelbras.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <curl/curl.h>
#include <fcntl.h>
#include <map>
#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
#include <netinet/in.h>
#include <poll.h>
#include <random>
#include <set>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

namespace onvif {

namespace {

std::string generateUuid() {
    auto seed = static_cast<unsigned int>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count());
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> dist(0, 15);
    const char* hex = "0123456789abcdef";
    const char* tpl = "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx";
    std::string out;
    out.reserve(36);
    for (const char* p = tpl; *p; ++p) {
        if (*p == 'x') {
            out.push_back(hex[dist(rng)]);
        } else if (*p == 'y') {
            out.push_back(hex[(dist(rng) & 0x3) | 0x8]);
        } else {
            out.push_back(*p);
        }
    }
    return out;
}

std::string xmlUnescape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            if (s.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 4; continue; }
            if (s.compare(i, 4, "&lt;") == 0)  { out.push_back('<'); i += 3; continue; }
            if (s.compare(i, 4, "&gt;") == 0)  { out.push_back('>'); i += 3; continue; }
            if (s.compare(i, 6, "&quot;") == 0){ out.push_back('"'); i += 5; continue; }
            if (s.compare(i, 6, "&apos;") == 0){ out.push_back('\''); i += 5; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string xmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&':  out += "&amp;"; break;
            case '<':  out += "&lt;"; break;
            case '>':  out += "&gt;"; break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            char hex[3] = {s[i + 1], s[i + 2], '\0'};
            out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
            i += 2;
        } else if (s[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

bool extractTagValue(const std::string& xml,
                     const std::string& localTag,
                     std::string& outVal,
                     std::size_t startPos = 0,
                     std::size_t* nextPos = nullptr) {
    std::size_t pos = startPos;
    while (pos < xml.size()) {
        std::size_t lt = xml.find('<', pos);
        if (lt == std::string::npos) return false;
        if (lt + 1 < xml.size() && (xml[lt + 1] == '/' || xml[lt + 1] == '?' || xml[lt + 1] == '!')) {
            pos = lt + 1;
            continue;
        }
        std::size_t gt = xml.find('>', lt + 1);
        if (gt == std::string::npos) return false;

        std::size_t nameEnd = lt + 1;
        while (nameEnd < gt && !std::isspace(static_cast<unsigned char>(xml[nameEnd])) && xml[nameEnd] != '/') {
            ++nameEnd;
        }
        std::string fullName = xml.substr(lt + 1, nameEnd - (lt + 1));
        std::size_t colon = fullName.rfind(':');
        std::string local = (colon == std::string::npos) ? fullName : fullName.substr(colon + 1);

        if (local == localTag) {
            if (gt > lt + 1 && xml[gt - 1] == '/') {
                outVal.clear();
                if (nextPos) *nextPos = gt + 1;
                return true;
            }
            std::size_t search = gt + 1;
            while (search < xml.size()) {
                std::size_t closeLt = xml.find("</", search);
                if (closeLt == std::string::npos) return false;
                std::size_t closeGt = xml.find('>', closeLt + 2);
                if (closeGt == std::string::npos) return false;
                std::string closeFull = xml.substr(closeLt + 2, closeGt - (closeLt + 2));
                while (!closeFull.empty() && std::isspace(static_cast<unsigned char>(closeFull.back()))) {
                    closeFull.pop_back();
                }
                std::size_t cColon = closeFull.rfind(':');
                std::string cLocal = (cColon == std::string::npos) ? closeFull : closeFull.substr(cColon + 1);
                if (cLocal == localTag) {
                    outVal = xmlUnescape(xml.substr(gt + 1, closeLt - (gt + 1)));
                    if (nextPos) *nextPos = closeGt + 1;
                    return true;
                }
                search = closeGt + 1;
            }
            return false;
        }
        pos = gt + 1;
    }
    return false;
}

std::string extractAttribute(const std::string& openTag, const std::string& attrName) {
    std::size_t pos = openTag.find(attrName + "=");
    if (pos == std::string::npos) return "";
    pos += attrName.size() + 1;
    if (pos >= openTag.size()) return "";
    char quote = openTag[pos];
    if (quote != '"' && quote != '\'') return "";
    std::size_t end = openTag.find(quote, pos + 1);
    if (end == std::string::npos) return "";
    return xmlUnescape(openTag.substr(pos + 1, end - (pos + 1)));
}

struct XmlBlock {
    std::string openTag;
    std::string innerXml;
};

std::vector<XmlBlock> extractBlocks(const std::string& xml, const std::string& localTag) {
    std::vector<XmlBlock> blocks;
    std::size_t pos = 0;
    while (pos < xml.size()) {
        std::size_t lt = xml.find('<', pos);
        if (lt == std::string::npos) break;
        if (lt + 1 < xml.size() && (xml[lt + 1] == '/' || xml[lt + 1] == '?' || xml[lt + 1] == '!')) {
            pos = lt + 1;
            continue;
        }
        std::size_t gt = xml.find('>', lt + 1);
        if (gt == std::string::npos) break;

        std::size_t nameEnd = lt + 1;
        while (nameEnd < gt && !std::isspace(static_cast<unsigned char>(xml[nameEnd])) && xml[nameEnd] != '/') {
            ++nameEnd;
        }
        std::string fullName = xml.substr(lt + 1, nameEnd - (lt + 1));
        std::size_t colon = fullName.rfind(':');
        std::string local = (colon == std::string::npos) ? fullName : fullName.substr(colon + 1);

        if (local == localTag) {
            if (gt > lt + 1 && xml[gt - 1] == '/') {
                blocks.push_back({xml.substr(lt, gt - lt + 1), ""});
                pos = gt + 1;
                continue;
            }
            int depth = 1;
            std::size_t scan = gt + 1;
            std::size_t closeStart = std::string::npos;
            std::size_t closeEnd = std::string::npos;
            while (scan < xml.size() && depth > 0) {
                std::size_t nextLt = xml.find('<', scan);
                if (nextLt == std::string::npos) break;
                std::size_t nextGt = xml.find('>', nextLt + 1);
                if (nextGt == std::string::npos) break;

                bool isClose = (nextLt + 1 < xml.size() && xml[nextLt + 1] == '/');
                bool isSelfClose = (!isClose && nextGt > nextLt + 1 && xml[nextGt - 1] == '/');
                std::size_t nStart = isClose ? nextLt + 2 : nextLt + 1;
                std::size_t nEnd = nStart;
                while (nEnd < nextGt && !std::isspace(static_cast<unsigned char>(xml[nEnd])) && xml[nEnd] != '/') {
                    ++nEnd;
                }
                std::string fn = xml.substr(nStart, nEnd - nStart);
                std::size_t c = fn.rfind(':');
                std::string loc = (c == std::string::npos) ? fn : fn.substr(c + 1);

                if (loc == localTag) {
                    if (isClose) {
                        --depth;
                        if (depth == 0) {
                            closeStart = nextLt;
                            closeEnd = nextGt + 1;
                            break;
                        }
                    } else if (!isSelfClose) {
                        ++depth;
                    }
                }
                scan = nextGt + 1;
            }
            if (closeStart != std::string::npos) {
                blocks.push_back({
                    xml.substr(lt, gt - lt + 1),
                    xml.substr(gt + 1, closeStart - (gt + 1))
                });
                pos = closeEnd;
                continue;
            }
        }
        pos = gt + 1;
    }
    return blocks;
}

bool parseHttpHostPort(const std::string& url, std::string& outIp, int& outPort) {
    std::size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return false;
    std::size_t hostStart = schemeEnd + 3;
    if (hostStart >= url.size() || url[hostStart] == '[') {
        return false;
    }
    std::size_t pathStart = url.find('/', hostStart);
    std::string hostPort = (pathStart == std::string::npos)
                               ? url.substr(hostStart)
                               : url.substr(hostStart, pathStart - hostStart);
    std::size_t colon = hostPort.find(':');
    if (colon == std::string::npos) {
        outIp = hostPort;
        outPort = (url.rfind("https://", 0) == 0) ? 443 : 80;
    } else {
        outIp = hostPort.substr(0, colon);
        outPort = std::atoi(hostPort.substr(colon + 1).c_str());
        if (outPort <= 0) outPort = 80;
    }
    return !outIp.empty();
}

std::string pickIpv4Xaddr(const std::string& xaddrsField, const std::string& senderIp) {
    std::istringstream iss(xaddrsField);
    std::string token;
    std::string firstAny;
    while (iss >> token) {
        if (firstAny.empty()) firstAny = token;
        std::string ip;
        int port = 80;
        if (parseHttpHostPort(token, ip, port)) {
            if (ip == senderIp) return token;
            if (token.rfind("http://", 0) == 0) return token;
        }
    }
    return firstAny;
}

std::string extractScopeField(const std::string& scopes, const std::string& prefix) {
    std::istringstream iss(scopes);
    std::string tok;
    while (iss >> tok) {
        std::size_t pos = tok.find(prefix);
        if (pos != std::string::npos) {
            return urlDecode(tok.substr(pos + prefix.size()));
        }
    }
    return "";
}

std::string base64Encode(const unsigned char* data, std::size_t len) {
    std::size_t outLen = 0;
    mbedtls_base64_encode(nullptr, 0, &outLen, data, len);
    std::string out(outLen, '\0');
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(&out[0]), out.size(), &outLen, data, len) != 0) {
        return "";
    }
    out.resize(outLen);
    return out;
}

std::string currentUtcIso8601() {
    std::time_t now = std::time(nullptr);
    std::tm utc{};
    gmtime_r(&now, &utc);
    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                  utc.tm_hour, utc.tm_min, utc.tm_sec);
    return std::string(buf);
}

std::string buildWsSecurityHeader(const std::string& username,
                                  const std::string& password,
                                  const std::string& createdUtc) {
    if (username.empty()) return "";

    unsigned char nonce[16];
    auto seed = static_cast<unsigned int>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count());
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> byteDist(0, 255);
    for (int i = 0; i < 16; ++i) {
        nonce[i] = static_cast<unsigned char>(byteDist(rng));
    }

    std::string created = createdUtc.empty() ? currentUtcIso8601() : createdUtc;

    std::vector<unsigned char> concat;
    concat.reserve(16 + created.size() + password.size());
    concat.insert(concat.end(), nonce, nonce + 16);
    concat.insert(concat.end(), created.begin(), created.end());
    concat.insert(concat.end(), password.begin(), password.end());

    unsigned char sha1Hash[20];
    mbedtls_sha1_ret(concat.data(), concat.size(), sha1Hash);

    std::string nonceB64 = base64Encode(nonce, sizeof(nonce));
    std::string digestB64 = base64Encode(sha1Hash, sizeof(sha1Hash));

    std::ostringstream ss;
    ss << "<s:Header>"
       << "<Security s:mustUnderstand=\"1\" xmlns=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd\">"
       << "<UsernameToken>"
       << "<Username>" << xmlEscape(username) << "</Username>"
       << "<Password Type=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-username-token-profile-1.0#PasswordDigest\">"
       << digestB64 << "</Password>"
       << "<Nonce EncodingType=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-soap-message-security-1.0#Base64Binary\">"
       << nonceB64 << "</Nonce>"
       << "<Created xmlns=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd\">"
       << created << "</Created>"
       << "</UsernameToken>"
       << "</Security>"
       << "</s:Header>";
    return ss.str();
}

std::string buildSoapEnvelope(const std::string& bodyXml,
                              const std::string& username,
                              const std::string& password,
                              const std::string& createdUtc) {
    std::ostringstream ss;
    ss << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
       << "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
       << "xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" "
       << "xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" "
       << "xmlns:tt=\"http://www.onvif.org/ver10/schema\" "
       << "xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\">"
       << buildWsSecurityHeader(username, password, createdUtc)
       << "<s:Body>" << bodyXml << "</s:Body>"
       << "</s:Envelope>";
    return ss.str();
}

std::size_t curlWriteCallback(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    std::size_t total = size * nmemb;
    if (out->size() + total > 512 * 1024) {
        return 0;
    }
    out->append(ptr, total);
    return total;
}

struct SoapResponse {
    bool curlOk = false;
    long httpCode = 0;
    std::string body;
    std::string curlError;
};

SoapResponse sendSoapRequest(const std::string& url,
                             const std::string& soapAction,
                             const std::string& envelope,
                             const std::string& username,
                             const std::string& password,
                             long timeoutSec = 4) {
    SoapResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.curlError = "curl_easy_init falhou";
        return resp;
    }

    struct curl_slist* headers = nullptr;
    std::string contentType = "Content-Type: application/soap+xml; charset=utf-8";
    if (!soapAction.empty()) {
        contentType += "; action=\"" + soapAction + "\"";
    }
    headers = curl_slist_append(headers, contentType.c_str());
    headers = curl_slist_append(headers, "Expect:");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, envelope.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(envelope.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, timeoutSec);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeoutSec);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);

    if (!username.empty()) {
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_ANY);
        curl_easy_setopt(curl, CURLOPT_USERNAME, username.c_str());
        curl_easy_setopt(curl, CURLOPT_PASSWORD, password.c_str());
    }

    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) {
        resp.curlOk = true;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.httpCode);
    } else {
        resp.curlError = curl_easy_strerror(res);
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return resp;
}

std::string queryDeviceUtcTime(const std::string& deviceXaddr) {
    std::string env = buildSoapEnvelope("<tds:GetSystemDateAndTime/>", "", "", "");
    SoapResponse resp = sendSoapRequest(
        deviceXaddr,
        "http://www.onvif.org/ver10/device/wsdl/GetSystemDateAndTime",
        env, "", "", 2);
    if (!resp.curlOk || resp.httpCode != 200) {
        return currentUtcIso8601();
    }

    std::string utcBlock;
    if (!extractTagValue(resp.body, "UTCDateTime", utcBlock)) {
        return currentUtcIso8601();
    }

    std::string y, mo, d, h, mi, s;
    if (extractTagValue(utcBlock, "Year", y) &&
        extractTagValue(utcBlock, "Month", mo) &&
        extractTagValue(utcBlock, "Day", d) &&
        extractTagValue(utcBlock, "Hour", h) &&
        extractTagValue(utcBlock, "Minute", mi) &&
        extractTagValue(utcBlock, "Second", s)) {
        char buf[80];
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                      std::atoi(y.c_str()), std::atoi(mo.c_str()), std::atoi(d.c_str()),
                      std::atoi(h.c_str()), std::atoi(mi.c_str()), std::atoi(s.c_str()));
        return std::string(buf);
    }
    return currentUtcIso8601();
}

// Fast non-blocking batch TCP port probe on a list of IPv4 hosts
std::vector<std::string> scanPortBatch(const std::vector<std::string>& ips,
                                       int port,
                                       int timeoutMs,
                                       const std::atomic<bool>* cancelFlag) {
    std::vector<std::string> openIps;
    constexpr std::size_t kBatchSize = 28; // Safe for Switch BSD socket limits

    for (std::size_t offset = 0; offset < ips.size(); offset += kBatchSize) {
        if (cancelFlag && cancelFlag->load()) break;

        std::size_t end = std::min(ips.size(), offset + kBatchSize);
        struct Pending {
            int fd = -1;
            std::string ip;
        };
        std::vector<Pending> batch;
        std::vector<struct pollfd> pfds;
        batch.reserve(end - offset);
        pfds.reserve(end - offset);

        for (std::size_t i = offset; i < end; ++i) {
            int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) continue;

            int flags = fcntl(fd, F_GETFL, 0);
            if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

            struct sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<uint16_t>(port));
            inet_pton(AF_INET, ips[i].c_str(), &addr.sin_addr);

            int rc = connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
            if (rc == 0) {
                openIps.push_back(ips[i]);
                close(fd);
            } else if (errno == EINPROGRESS) {
                struct pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfds.push_back(pfd);
                batch.push_back({fd, ips[i]});
            } else {
                close(fd);
            }
        }

        if (!batch.empty()) {
            int ready = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), timeoutMs);
            if (ready > 0) {
                for (std::size_t i = 0; i < batch.size(); ++i) {
                    if (pfds[i].revents & POLLOUT) {
                        int err = 0;
                        socklen_t len = sizeof(err);
                        if (getsockopt(batch[i].fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0) {
                            openIps.push_back(batch[i].ip);
                        }
                    }
                }
            }
            for (const auto& p : batch) {
                close(p.fd);
            }
        }
    }

    return openIps;
}

bool tcpQuickCheck(const std::string& ip, int port, int timeoutMs) {
    auto res = scanPortBatch({ip}, port, timeoutMs, nullptr);
    return !res.empty();
}

// Lightweight RTSP DESCRIBE probe using libcurl to verify a candidate RTSP path without opening FFmpeg
int probeRtspDescribe(const std::string& rtspUrl, const std::string& user, const std::string& pass) {
    CURL* curl = curl_easy_init();
    if (!curl) return 0;

    std::string body;
    curl_easy_setopt(curl, CURLOPT_URL, rtspUrl.c_str());
    curl_easy_setopt(curl, CURLOPT_RTSP_STREAM_URI, rtspUrl.c_str());
    curl_easy_setopt(curl, CURLOPT_RTSP_REQUEST, static_cast<long>(CURL_RTSPREQ_DESCRIBE));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 2L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 2L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    if (!user.empty()) {
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_ANY);
        curl_easy_setopt(curl, CURLOPT_USERNAME, user.c_str());
        curl_easy_setopt(curl, CURLOPT_PASSWORD, pass.c_str());
    }

    long code = 0;
    CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    }
    curl_easy_cleanup(curl);
    return static_cast<int>(code);
}

bool isAuthFaultBody(const std::string& body) {
    return body.find("NotAuthorized") != std::string::npos ||
           body.find("Unauthorized") != std::string::npos ||
           body.find("FailedAuthentication") != std::string::npos ||
           body.find("InvalidSecurity") != std::string::npos ||
           body.find("401") != std::string::npos;
}

int parseQueryInt(const std::string& url, const std::string& key) {
    std::string needle = key + "=";
    std::size_t pos = url.find(needle);
    if (pos == std::string::npos) return -1;
    pos += needle.size();
    if (pos >= url.size() || !std::isdigit(static_cast<unsigned char>(url[pos]))) return -1;
    return std::atoi(url.c_str() + pos);
}

std::string deriveFallbackPtzXaddr(const std::string& mediaXaddr, const std::string& deviceXaddr) {
    std::string base = !mediaXaddr.empty() ? mediaXaddr : deviceXaddr;
    if (base.empty()) return "";
    // Many cameras serve PTZ on the exact same /onvif/ptz_service or /onvif/media_service URL
    std::size_t mediaPos = base.find("media_service");
    if (mediaPos != std::string::npos) {
        std::string cand = base;
        cand.replace(mediaPos, 13, "ptz_service");
        return cand;
    }
    std::size_t devPos = base.find("device_service");
    if (devPos != std::string::npos) {
        std::string cand = base;
        cand.replace(devPos, 14, "ptz_service");
        return cand;
    }
    return base;
}

} // namespace

std::vector<DiscoveredDevice> discoverDevices(int timeoutMs, const std::atomic<bool>* cancelFlag) {
    std::vector<DiscoveredDevice> found;
    std::set<std::string> seenIps;

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return found;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int bcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    unsigned char ttl = 2;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    struct sockaddr_in localAddr{};
    localAddr.sin_family = AF_INET;
    localAddr.sin_addr.s_addr = htonl(INADDR_ANY);
    localAddr.sin_port = htons(0);
    bind(sock, reinterpret_cast<struct sockaddr*>(&localAddr), sizeof(localAddr));

    auto buildProbe = [](const char* types) {
        std::ostringstream ss;
        ss << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
           << "<e:Envelope xmlns:e=\"http://www.w3.org/2003/05/soap-envelope\" "
           << "xmlns:w=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
           << "xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
           << "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\" "
           << "xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\">"
           << "<e:Header>"
           << "<w:MessageID>uuid:" << generateUuid() << "</w:MessageID>"
           << "<w:To e:mustUnderstand=\"true\">urn:schemas-xmlsoap-org:ws:2005:04:discovery</w:To>"
           << "<w:Action a:mustUnderstand=\"true\" xmlns:a=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\">"
           << "http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</w:Action>"
           << "</e:Header>"
           << "<e:Body><d:Probe><d:Types>" << types << "</d:Types></d:Probe></e:Body>"
           << "</e:Envelope>";
        return ss.str();
    };

    struct sockaddr_in mcastAddr{};
    mcastAddr.sin_family = AF_INET;
    mcastAddr.sin_port = htons(3702);
    inet_pton(AF_INET, "239.255.255.250", &mcastAddr.sin_addr);

    struct sockaddr_in bcastAddr{};
    bcastAddr.sin_family = AF_INET;
    bcastAddr.sin_port = htons(3702);
    bcastAddr.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    auto sendProbes = [&]() {
        std::string p1 = buildProbe("dn:NetworkVideoTransmitter");
        std::string p2 = buildProbe("tds:Device");
        sendto(sock, p1.data(), p1.size(), 0, reinterpret_cast<struct sockaddr*>(&mcastAddr), sizeof(mcastAddr));
        sendto(sock, p2.data(), p2.size(), 0, reinterpret_cast<struct sockaddr*>(&mcastAddr), sizeof(mcastAddr));
        sendto(sock, p1.data(), p1.size(), 0, reinterpret_cast<struct sockaddr*>(&bcastAddr), sizeof(bcastAddr));
    };

    sendProbes();

    auto startTime = std::chrono::steady_clock::now();
    bool sentSecondBurst = false;
    std::vector<char> rxBuf(16384);

    while (true) {
        if (cancelFlag && cancelFlag->load()) break;

        auto now = std::chrono::steady_clock::now();
        int elapsedMs = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - startTime).count());
        if (elapsedMs >= timeoutMs) break;

        if (!sentSecondBurst && elapsedMs >= 450) {
            sendProbes();
            sentSecondBurst = true;
        }

        int remainMs = timeoutMs - elapsedMs;
        int waitMs = std::min(remainMs, 150);

        struct pollfd pfd{};
        pfd.fd = sock;
        pfd.events = POLLIN;
        int ready = poll(&pfd, 1, waitMs);
        if (ready <= 0 || !(pfd.revents & POLLIN)) continue;

        struct sockaddr_in sender{};
        socklen_t senderLen = sizeof(sender);
        ssize_t n = recvfrom(sock, rxBuf.data(), rxBuf.size() - 1, 0,
                             reinterpret_cast<struct sockaddr*>(&sender), &senderLen);
        if (n <= 0) continue;
        rxBuf[static_cast<std::size_t>(n)] = '\0';

        char ipStr[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &sender.sin_addr, ipStr, sizeof(ipStr));
        std::string senderIp(ipStr);

        std::string xml(rxBuf.data(), static_cast<std::size_t>(n));
        std::string xaddrs;
        if (!extractTagValue(xml, "XAddrs", xaddrs) || xaddrs.empty()) {
            continue;
        }

        std::string chosenXaddr = pickIpv4Xaddr(xaddrs, senderIp);
        if (chosenXaddr.empty()) continue;

        DiscoveredDevice dev;
        dev.xaddr = chosenXaddr;
        dev.ip = senderIp;
        dev.port = 80;
        std::string parsedIp;
        int parsedPort = 80;
        if (parseHttpHostPort(chosenXaddr, parsedIp, parsedPort)) {
            dev.ip = parsedIp;
            dev.port = parsedPort;
        }

        if (seenIps.count(dev.ip)) continue;
        seenIps.insert(dev.ip);

        std::string scopes;
        if (extractTagValue(xml, "Scopes", scopes)) {
            dev.scopes = scopes;
            dev.name = extractScopeField(scopes, "onvif://www.onvif.org/name/");
            dev.hardware = extractScopeField(scopes, "onvif://www.onvif.org/hardware/");
        }

        if (dev.name.empty()) {
            dev.name = dev.hardware.empty() ? ("ONVIF " + dev.ip) : dev.hardware;
        }

        found.push_back(std::move(dev));
    }

    close(sock);

    std::sort(found.begin(), found.end(), [](const DiscoveredDevice& a, const DiscoveredDevice& b) {
        return a.ip < b.ip;
    });
    return found;
}

std::vector<DiscoveredDevice> discoverSubnetDevices(
    const std::string& localIp,
    const std::vector<DiscoveredDevice>& alreadyFound,
    const std::atomic<bool>* cancelFlag,
    const std::function<void(const std::string&)>& progressCb) {
    std::vector<DiscoveredDevice> extra;

    std::size_t lastDot = localIp.rfind('.');
    if (lastDot == std::string::npos) return extra;
    std::string prefix = localIp.substr(0, lastDot + 1);

    std::set<std::string> skipIps;
    skipIps.insert(localIp);
    for (const auto& d : alreadyFound) {
        skipIps.insert(d.ip);
    }

    std::vector<std::string> candidates;
    candidates.reserve(254);
    for (int host = 1; host <= 254; ++host) {
        std::string ip = prefix + std::to_string(host);
        if (!skipIps.count(ip)) {
            candidates.push_back(std::move(ip));
        }
    }

    if (progressCb) {
        progressCb("Varrendo sub-rede " + prefix + "0/24 (porta RTSP 554)...");
    }
    auto rtspHosts = scanPortBatch(candidates, 554, 170, cancelFlag);

    if (cancelFlag && cancelFlag->load()) return extra;

    // Also probe popular ONVIF-specific ports for cameras where 554 may be closed or non-standard (Tapo 2020, ICSEE/Yoosee 8899)
    if (progressCb) {
        progressCb("Verificando cameras ONVIF (portas 2020 / 8899)...");
    }
    auto tapoHosts = scanPortBatch(candidates, 2020, 140, cancelFlag);
    auto icseeHosts = scanPortBatch(candidates, 8899, 140, cancelFlag);

    std::map<std::string, DiscoveredDevice> byIp;

    for (const auto& ip : rtspHosts) {
        DiscoveredDevice d;
        d.ip = ip;
        d.rtspPort = 554;
        d.hasRtspPort = true;
        d.port = 80;
        d.name = "Camera " + ip;
        byIp[ip] = d;
    }
    for (const auto& ip : tapoHosts) {
        auto& d = byIp[ip];
        d.ip = ip;
        d.port = 2020;
        d.xaddr = "http://" + ip + ":2020/onvif/device_service";
        if (d.name.empty()) d.name = "Camera Tapo/ONVIF " + ip;
    }
    for (const auto& ip : icseeHosts) {
        auto& d = byIp[ip];
        d.ip = ip;
        d.port = 8899;
        d.xaddr = "http://" + ip + ":8899/onvif/device_service";
        if (d.name.empty()) d.name = "Camera PTZ/ONVIF " + ip;
    }

    // For RTSP hosts without a detected ONVIF port yet, quickly probe common ONVIF HTTP ports
    static const int kOnvifPorts[] = {80, 8000, 8080, 5000};
    for (auto& kv : byIp) {
        if (cancelFlag && cancelFlag->load()) break;
        auto& d = kv.second;
        if (!d.xaddr.empty()) continue;

        for (int p : kOnvifPorts) {
            if (tcpQuickCheck(d.ip, p, 160)) {
                d.port = p;
                d.xaddr = "http://" + d.ip + (p == 80 ? "" : (":" + std::to_string(p))) + "/onvif/device_service";
                break;
            }
        }
    }

    for (auto& kv : byIp) {
        extra.push_back(std::move(kv.second));
    }
    return extra;
}

ResolveResult resolveDevice(const std::string& deviceXaddr,
                            const std::string& username,
                            const std::string& password) {
    ResolveResult result;
    result.usedUsername = username;
    result.usedPassword = password;

    if (deviceXaddr.empty()) {
        result.errorMessage = "XAddr ONVIF vazio";
        return result;
    }

    std::string deviceUtc = queryDeviceUtcTime(deviceXaddr);

    // Step 1: Try GetServices (best way to detect Media + PTZ on modern cameras like Tapo, Intelbras Mibo, Hikvision)
    {
        std::string body =
            "<tds:GetServices>"
            "<tds:IncludeCapability>true</tds:IncludeCapability>"
            "</tds:GetServices>";
        std::string env = buildSoapEnvelope(body, username, password, deviceUtc);
        SoapResponse resp = sendSoapRequest(
            deviceXaddr,
            "http://www.onvif.org/ver10/device/wsdl/GetServices",
            env, username, password, 3);

        if (resp.curlOk && resp.httpCode == 200) {
            auto svcBlocks = extractBlocks(resp.body, "Service");
            for (const auto& blk : svcBlocks) {
                std::string ns, xaddr;
                extractTagValue(blk.innerXml, "Namespace", ns);
                extractTagValue(blk.innerXml, "XAddr", xaddr);
                if (xaddr.empty()) continue;
                if (ns.find("/media/") != std::string::npos && result.mediaXaddr.empty()) {
                    result.mediaXaddr = xaddr;
                } else if (ns.find("/ptz/") != std::string::npos && result.ptzXaddr.empty()) {
                    result.ptzXaddr = xaddr;
                    result.ptzSupported = true;
                }
            }
        }
    }

    // Step 2: GetCapabilities (classic ONVIF Profile S)
    {
        std::string body =
            "<tds:GetCapabilities>"
            "<tds:Category>All</tds:Category>"
            "</tds:GetCapabilities>";
        std::string env = buildSoapEnvelope(body, username, password, deviceUtc);
        SoapResponse resp = sendSoapRequest(
            deviceXaddr,
            "http://www.onvif.org/ver10/device/wsdl/GetCapabilities",
            env, username, password, 4);

        if (!resp.curlOk) {
            result.errorMessage = "Falha de rede: " + resp.curlError;
            return result;
        }
        result.httpCode = static_cast<int>(resp.httpCode);
        if (resp.httpCode == 401 || resp.httpCode == 403 || isAuthFaultBody(resp.body)) {
            result.authFailed = true;
            result.errorMessage = "Autenticacao recusada (HTTP " + std::to_string(resp.httpCode) + ").";
            return result;
        }

        if (result.mediaXaddr.empty()) {
            std::string mediaBlock;
            if (extractTagValue(resp.body, "Media", mediaBlock)) {
                extractTagValue(mediaBlock, "XAddr", result.mediaXaddr);
            }
        }
        if (result.ptzXaddr.empty()) {
            std::string ptzBlock;
            if (extractTagValue(resp.body, "PTZ", ptzBlock)) {
                extractTagValue(ptzBlock, "XAddr", result.ptzXaddr);
                if (!result.ptzXaddr.empty()) {
                    result.ptzSupported = true;
                }
            }
        }
    }

    if (result.mediaXaddr.empty()) {
        result.mediaXaddr = deviceXaddr;
    }

    // Step 3: GetDeviceInformation (best effort)
    {
        std::string env = buildSoapEnvelope("<tds:GetDeviceInformation/>", username, password, deviceUtc);
        SoapResponse resp = sendSoapRequest(
            deviceXaddr,
            "http://www.onvif.org/ver10/device/wsdl/GetDeviceInformation",
            env, username, password, 3);
        if (resp.curlOk && resp.httpCode == 200) {
            extractTagValue(resp.body, "Manufacturer", result.manufacturer);
            extractTagValue(resp.body, "Model", result.model);
        }
    }

    // Step 4: GetProfiles on Media service
    std::vector<OnvifProfile> profiles;
    bool anyProfileHasPtz = false;
    {
        std::string env = buildSoapEnvelope("<trt:GetProfiles/>", username, password, deviceUtc);
        SoapResponse resp = sendSoapRequest(
            result.mediaXaddr,
            "http://www.onvif.org/ver10/media/wsdl/GetProfiles",
            env, username, password, 4);

        if (!resp.curlOk) {
            result.errorMessage = "Erro em GetProfiles: " + resp.curlError;
            return result;
        }
        result.httpCode = static_cast<int>(resp.httpCode);
        if (resp.httpCode == 401 || resp.httpCode == 403 || isAuthFaultBody(resp.body)) {
            result.authFailed = true;
            result.errorMessage = "Sem permissao ONVIF (HTTP " + std::to_string(resp.httpCode) + ").";
            return result;
        }
        if (resp.httpCode != 200) {
            std::string faultReason;
            extractTagValue(resp.body, "Text", faultReason);
            result.errorMessage = "ONVIF GetProfiles HTTP " + std::to_string(resp.httpCode) +
                                  (faultReason.empty() ? "" : (": " + faultReason));
            return result;
        }

        auto blocks = extractBlocks(resp.body, "Profiles");
        for (const auto& blk : blocks) {
            OnvifProfile p;
            p.token = extractAttribute(blk.openTag, "token");
            if (p.token.empty()) continue;
            extractTagValue(blk.innerXml, "Name", p.name);
            if (p.name.empty()) p.name = p.token;

            std::string vecXml;
            if (extractTagValue(blk.innerXml, "VideoEncoderConfiguration", vecXml)) {
                extractTagValue(vecXml, "Encoding", p.encoding);
                std::string wStr, hStr;
                if (extractTagValue(vecXml, "Width", wStr)) p.width = std::atoi(wStr.c_str());
                if (extractTagValue(vecXml, "Height", hStr)) p.height = std::atoi(hStr.c_str());
            }

            if (blk.innerXml.find("PTZConfiguration") != std::string::npos ||
                blk.innerXml.find("PanTiltLimits") != std::string::npos ||
                !result.ptzXaddr.empty()) {
                p.hasPtz = true;
                anyProfileHasPtz = true;
            }

            profiles.push_back(std::move(p));
            if (profiles.size() >= 32) break;
        }
    }

    if (anyProfileHasPtz) {
        result.ptzSupported = true;
        if (result.ptzXaddr.empty()) {
            result.ptzXaddr = deriveFallbackPtzXaddr(result.mediaXaddr, deviceXaddr);
        }
    }

    if (profiles.empty()) {
        result.errorMessage = "Nenhum perfil de midia ONVIF encontrado.";
        return result;
    }

    // Step 5: GetStreamUri for each profile
    for (auto& prof : profiles) {
        std::ostringstream body;
        body << "<trt:GetStreamUri>"
             << "<trt:StreamSetup>"
             << "<tt:Stream>RTP-Unicast</tt:Stream>"
             << "<tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport>"
             << "</trt:StreamSetup>"
             << "<trt:ProfileToken>" << xmlEscape(prof.token) << "</trt:ProfileToken>"
             << "</trt:GetStreamUri>";

        std::string env = buildSoapEnvelope(body.str(), username, password, deviceUtc);
        SoapResponse resp = sendSoapRequest(
            result.mediaXaddr,
            "http://www.onvif.org/ver10/media/wsdl/GetStreamUri",
            env, username, password, 3);

        if (resp.curlOk && resp.httpCode == 200) {
            std::string uri;
            if (extractTagValue(resp.body, "Uri", uri) && !uri.empty()) {
                prof.rtspUri = intelbras::injectRtspCredentials(uri, username, password);
            }
        }
    }

    for (auto& p : profiles) {
        if (!p.rtspUri.empty()) {
            result.profiles.push_back(std::move(p));
        }
    }

    if (result.profiles.empty()) {
        result.errorMessage = "GetStreamUri nao retornou URLs RTSP validas.";
        return result;
    }

    result.ok = true;
    return result;
}

ResolveResult autoResolveDevice(const DiscoveredDevice& dev,
                                const std::string& preferredUser,
                                const std::string& preferredPass) {
    struct Cred {
        std::string user;
        std::string pass;
    };

    std::vector<Cred> creds;
    auto pushUnique = [&](const std::string& u, const std::string& p) {
        for (const auto& c : creds) {
            if (c.user == u && c.pass == p) return;
        }
        creds.push_back({u, p});
    };

    // Preferred user credentials first, then common factory defaults
    pushUnique(preferredUser, preferredPass);
    pushUnique("", "");
    pushUnique("admin", "");
    pushUnique("admin", "admin");
    pushUnique("admin", "123456");
    pushUnique("admin", "admin123");
    pushUnique("admin", "12345");

    ResolveResult lastRes;

    // 1. Try ONVIF SOAP auto-resolution across credential list
    if (!dev.xaddr.empty()) {
        for (const auto& c : creds) {
            ResolveResult res = resolveDevice(dev.xaddr, c.user, c.pass);
            if (res.ok) {
                return res;
            }
            lastRes = res;
            // If it failed due to network error (not auth), no need to retry other credentials
            if (!res.authFailed && res.httpCode == 0) {
                break;
            }
        }
    }

    // 2. Fallback: if port 554 (RTSP) is open on the device, probe standard RTSP paths directly
    // (handles Intelbras DVRs with ONVIF disabled or RTSP-only cameras automatically!)
    bool rtspOpen = dev.hasRtspPort || tcpQuickCheck(dev.ip, dev.rtspPort, 200);
    if (rtspOpen) {
        struct PathTemplate {
            const char* mainPath;
            const char* subPath;
            const char* brand;
            bool isIntelbrasDvr;
        };
        static const PathTemplate kTemplates[] = {
            {"/cam/realmonitor?channel=1&subtype=0", "/cam/realmonitor?channel=1&subtype=1", "Intelbras/Dahua", true},
            {"/stream1", "/stream2", "Tapo/RTSP", false},
            {"/live/ch00_0", "/live/ch00_1", "IP Cam RTSP", false},
            {"/onvif1", "/onvif2", "PTZ/RTSP", false},
            {"/Streaming/Channels/101", "/Streaming/Channels/102", "Hikvision", false},
            {"/h264Preview_01_main", "/h264Preview_01_sub", "Reolink", false},
            {"/11", "/12", "IP Cam RTSP", false},
        };

        for (const auto& c : creds) {
            bool saw401OnThisCred = false;
            for (const auto& tpl : kTemplates) {
                std::string rawUrl = "rtsp://" + dev.ip + ":" + std::to_string(dev.rtspPort) + tpl.mainPath;
                int code = probeRtspDescribe(rawUrl, c.user, c.pass);
                if (code == 200) {
                    ResolveResult res;
                    res.ok = true;
                    res.usedUsername = c.user;
                    res.usedPassword = c.pass;
                    res.manufacturer = tpl.brand;
                    res.model = tpl.isIntelbrasDvr ? "DVR/NVR RTSP" : "Camera RTSP";

                    if (tpl.isIntelbrasDvr) {
                        // Probe additional DVR channels (up to 8) automatically!
                        for (int ch = 1; ch <= 8; ++ch) {
                            std::string chMain = "rtsp://" + dev.ip + ":" + std::to_string(dev.rtspPort) +
                                                 "/cam/realmonitor?channel=" + std::to_string(ch) + "&subtype=0";
                            if (ch > 1 && probeRtspDescribe(chMain, c.user, c.pass) != 200) {
                                break;
                            }
                            OnvifProfile pm;
                            pm.token = "ch" + std::to_string(ch) + "_main";
                            pm.name = "Canal " + std::to_string(ch);
                            pm.rtspUri = intelbras::buildRtspUrl(dev.ip, dev.rtspPort, c.user, c.pass, ch, 0);
                            pm.width = 1920;
                            pm.height = 1080;
                            res.profiles.push_back(std::move(pm));

                            OnvifProfile ps;
                            ps.token = "ch" + std::to_string(ch) + "_sub";
                            ps.name = "Canal " + std::to_string(ch) + " Extra";
                            ps.rtspUri = intelbras::buildRtspUrl(dev.ip, dev.rtspPort, c.user, c.pass, ch, 1);
                            ps.width = 640;
                            ps.height = 360;
                            res.profiles.push_back(std::move(ps));
                        }
                    } else {
                        OnvifProfile pm;
                        pm.token = "main";
                        pm.name = "Principal";
                        pm.rtspUri = intelbras::injectRtspCredentials(rawUrl, c.user, c.pass);
                        pm.width = 1920;
                        pm.height = 1080;
                        res.profiles.push_back(std::move(pm));

                        if (tpl.subPath && tpl.subPath[0]) {
                            std::string subRaw = "rtsp://" + dev.ip + ":" + std::to_string(dev.rtspPort) + tpl.subPath;
                            if (probeRtspDescribe(subRaw, c.user, c.pass) == 200) {
                                OnvifProfile ps;
                                ps.token = "sub";
                                ps.name = "Extra";
                                ps.rtspUri = intelbras::injectRtspCredentials(subRaw, c.user, c.pass);
                                ps.width = 640;
                                ps.height = 360;
                                res.profiles.push_back(std::move(ps));
                            }
                        }
                    }
                    return res;
                } else if (code == 401 || code == 403) {
                    saw401OnThisCred = true;
                    lastRes.authFailed = true;
                    lastRes.httpCode = code;
                    lastRes.errorMessage = "Camera/DVR exige senha (HTTP 401).";
                }
            }
            // If none of the paths even replied 401/200, don't keep looping creds
            if (!saw401OnThisCred && !lastRes.authFailed) {
                break;
            }
        }
    }

    return lastRes;
}

std::vector<CameraEntry> buildCameraEntries(const DiscoveredDevice& dev,
                                            const ResolveResult& res) {
    std::vector<CameraEntry> out;

    std::string baseName = !dev.name.empty() ? dev.name :
                           (!res.model.empty() ? res.model : ("Camera " + dev.ip));

    if (!res.ok || res.profiles.empty()) {
        CameraEntry cam;
        cam.id = "onvif_" + dev.ip + "_" + std::to_string(dev.port);
        cam.name = baseName;
        cam.ip = dev.ip;
        cam.rtspPort = dev.rtspPort;
        cam.onvifPort = dev.port;
        cam.xaddr = dev.xaddr;
        cam.username = res.usedUsername;
        cam.password = res.usedPassword;
        cam.manufacturer = res.manufacturer;
        cam.model = !res.model.empty() ? res.model : dev.hardware;
        cam.source = CameraSource::ONVIF;
        cam.onvifResolved = false;
        out.push_back(std::move(cam));
        return out;
    }

    // Check if profiles belong to multi-channel DVR with ?channel=N&subtype=S (Intelbras / Dahua)
    std::map<int, std::vector<OnvifProfile>> byChannel;
    bool hasChannelParam = false;
    for (const auto& p : res.profiles) {
        int ch = parseQueryInt(p.rtspUri, "channel");
        if (ch > 0) {
            hasChannelParam = true;
            byChannel[ch].push_back(p);
        }
    }

    if (hasChannelParam && byChannel.size() >= 1) {
        bool multiCh = (byChannel.size() > 1);
        for (auto& kv : byChannel) {
            int ch = kv.first;
            auto& list = kv.second;
            std::sort(list.begin(), list.end(), [](const OnvifProfile& a, const OnvifProfile& b) {
                int subA = parseQueryInt(a.rtspUri, "subtype");
                int subB = parseQueryInt(b.rtspUri, "subtype");
                if (subA != subB && subA >= 0 && subB >= 0) return subA < subB;
                return (a.width * a.height) > (b.width * b.height);
            });

            CameraEntry cam;
            cam.id = "onvif_" + dev.ip + "_ch" + std::to_string(ch);
            if (multiCh) {
                char buf[128];
                std::snprintf(buf, sizeof(buf), "%s - Cam %02d", baseName.c_str(), ch);
                cam.name = buf;
            } else {
                cam.name = baseName;
            }
            cam.ip = dev.ip;
            cam.rtspPort = dev.rtspPort;
            cam.onvifPort = dev.port;
            cam.xaddr = dev.xaddr;
            cam.mediaXaddr = res.mediaXaddr;
            cam.ptzXaddr = res.ptzXaddr;
            cam.ptzProfileToken = list.front().token;
            cam.ptzSupported = res.ptzSupported || list.front().hasPtz;
            cam.username = res.usedUsername;
            cam.password = res.usedPassword;
            cam.manufacturer = res.manufacturer;
            cam.model = !res.model.empty() ? res.model : dev.hardware;
            cam.channel = ch;
            cam.mainRtspUrl = list.front().rtspUri;
            if (list.size() >= 2) {
                cam.subRtspUrl = list.back().rtspUri;
            }
            cam.source = (res.manufacturer.find("Intelbras") != std::string::npos)
                             ? CameraSource::IntelbrasDVR
                             : CameraSource::ONVIF;
            cam.onvifResolved = true;
            out.push_back(std::move(cam));
        }
        return out;
    }

    // Single IP camera with 1-3 quality profiles (Main / Sub / Third stream) -> merge into 1 clean card!
    if (res.profiles.size() <= 3) {
        auto sorted = res.profiles;
        std::sort(sorted.begin(), sorted.end(), [](const OnvifProfile& a, const OnvifProfile& b) {
            return (a.width * a.height) > (b.width * b.height);
        });

        CameraEntry cam;
        cam.id = "onvif_" + dev.ip + "_" + std::to_string(dev.port);
        cam.name = baseName;
        cam.ip = dev.ip;
        cam.rtspPort = dev.rtspPort;
        cam.onvifPort = dev.port;
        cam.xaddr = dev.xaddr;
        cam.mediaXaddr = res.mediaXaddr;
        cam.ptzXaddr = res.ptzXaddr;
        cam.ptzProfileToken = sorted.front().token;
        cam.ptzSupported = res.ptzSupported || sorted.front().hasPtz;
        cam.username = res.usedUsername;
        cam.password = res.usedPassword;
        cam.manufacturer = res.manufacturer;
        cam.model = !res.model.empty() ? res.model : dev.hardware;
        cam.mainRtspUrl = sorted.front().rtspUri;
        if (sorted.size() >= 2) {
            cam.subRtspUrl = sorted.back().rtspUri;
        }
        cam.source = CameraSource::ONVIF;
        cam.onvifResolved = true;
        out.push_back(std::move(cam));
        return out;
    }

    // Generic multi-profile NVR/DVR without channel= query param
    for (std::size_t i = 0; i < res.profiles.size(); ++i) {
        const auto& prof = res.profiles[i];
        CameraEntry cam;
        cam.id = "onvif_" + dev.ip + "_" + prof.token;
        cam.name = baseName + " - " + prof.name;
        cam.ip = dev.ip;
        cam.rtspPort = dev.rtspPort;
        cam.onvifPort = dev.port;
        cam.xaddr = dev.xaddr;
        cam.mediaXaddr = res.mediaXaddr;
        cam.ptzXaddr = res.ptzXaddr;
        cam.ptzProfileToken = prof.token;
        cam.ptzSupported = res.ptzSupported || prof.hasPtz;
        cam.username = res.usedUsername;
        cam.password = res.usedPassword;
        cam.manufacturer = res.manufacturer;
        cam.model = !res.model.empty() ? res.model : dev.hardware;
        cam.mainRtspUrl = prof.rtspUri;
        cam.channel = static_cast<int>(i) + 1;
        cam.source = CameraSource::ONVIF;
        cam.onvifResolved = true;
        out.push_back(std::move(cam));
    }
    return out;
}

PtzResult ptzContinuousMove(const std::string& ptzXaddr,
                            const std::string& profileToken,
                            const std::string& username,
                            const std::string& password,
                            float panX,
                            float tiltY,
                            float zoom) {
    if (ptzXaddr.empty() || profileToken.empty()) return PtzResult::Failed;

    std::ostringstream vel;
    char panTiltBuf[128];
    std::snprintf(panTiltBuf, sizeof(panTiltBuf),
                  "<tt:PanTilt x=\"%.2f\" y=\"%.2f\"/>", panX, tiltY);
    vel << panTiltBuf;
    if (zoom > 0.05f || zoom < -0.05f) {
        char zoomBuf[64];
        std::snprintf(zoomBuf, sizeof(zoomBuf), "<tt:Zoom x=\"%.2f\"/>", zoom);
        vel << zoomBuf;
    }

    std::ostringstream body;
    body << "<tptz:ContinuousMove>"
         << "<tptz:ProfileToken>" << xmlEscape(profileToken) << "</tptz:ProfileToken>"
         << "<tptz:Velocity>" << vel.str() << "</tptz:Velocity>"
         << "<tptz:Timeout>PT2S</tptz:Timeout>"
         << "</tptz:ContinuousMove>";

    std::string env = buildSoapEnvelope(body.str(), username, password, "");
    SoapResponse resp = sendSoapRequest(
        ptzXaddr,
        "http://www.onvif.org/ver20/ptz/wsdl/ContinuousMove",
        env, username, password, 2);

    if (resp.curlOk && resp.httpCode == 200) {
        return PtzResult::Ok;
    }
    if (resp.body.find("ActionNotSupported") != std::string::npos ||
        resp.body.find("NotSupported") != std::string::npos ||
        resp.body.find("InvalidArgVal") != std::string::npos) {
        return PtzResult::NotSupported;
    }
    return PtzResult::Failed;
}

PtzResult ptzRelativeMove(const std::string& ptzXaddr,
                          const std::string& profileToken,
                          const std::string& username,
                          const std::string& password,
                          float panDelta,
                          float tiltDelta,
                          float zoomDelta) {
    if (ptzXaddr.empty() || profileToken.empty()) return PtzResult::Failed;

    std::ostringstream trans;
    char ptBuf[128];
    std::snprintf(ptBuf, sizeof(ptBuf),
                  "<tt:PanTilt x=\"%.2f\" y=\"%.2f\"/>", panDelta, tiltDelta);
    trans << ptBuf;
    if (zoomDelta > 0.02f || zoomDelta < -0.02f) {
        char zBuf[64];
        std::snprintf(zBuf, sizeof(zBuf), "<tt:Zoom x=\"%.2f\"/>", zoomDelta);
        trans << zBuf;
    }

    std::ostringstream body;
    body << "<tptz:RelativeMove>"
         << "<tptz:ProfileToken>" << xmlEscape(profileToken) << "</tptz:ProfileToken>"
         << "<tptz:Translation>" << trans.str() << "</tptz:Translation>"
         << "</tptz:RelativeMove>";

    std::string env = buildSoapEnvelope(body.str(), username, password, "");
    SoapResponse resp = sendSoapRequest(
        ptzXaddr,
        "http://www.onvif.org/ver20/ptz/wsdl/RelativeMove",
        env, username, password, 2);

    return (resp.curlOk && resp.httpCode == 200) ? PtzResult::Ok : PtzResult::Failed;
}

bool ptzStop(const std::string& ptzXaddr,
             const std::string& profileToken,
             const std::string& username,
             const std::string& password) {
    if (ptzXaddr.empty() || profileToken.empty()) return false;

    std::ostringstream body;
    body << "<tptz:Stop>"
         << "<tptz:ProfileToken>" << xmlEscape(profileToken) << "</tptz:ProfileToken>"
         << "<tptz:PanTilt>true</tptz:PanTilt>"
         << "<tptz:Zoom>true</tptz:Zoom>"
         << "</tptz:Stop>";

    std::string env = buildSoapEnvelope(body.str(), username, password, "");
    SoapResponse resp = sendSoapRequest(
        ptzXaddr,
        "http://www.onvif.org/ver20/ptz/wsdl/Stop",
        env, username, password, 2);
    return resp.curlOk && resp.httpCode == 200;
}

bool ptzGotoHome(const std::string& ptzXaddr,
                 const std::string& profileToken,
                 const std::string& username,
                 const std::string& password) {
    if (ptzXaddr.empty() || profileToken.empty()) return false;

    std::ostringstream body;
    body << "<tptz:GotoHomePosition>"
         << "<tptz:ProfileToken>" << xmlEscape(profileToken) << "</tptz:ProfileToken>"
         << "</tptz:GotoHomePosition>";

    std::string env = buildSoapEnvelope(body.str(), username, password, "");
    SoapResponse resp = sendSoapRequest(
        ptzXaddr,
        "http://www.onvif.org/ver20/ptz/wsdl/GotoHomePosition",
        env, username, password, 2);
    return resp.curlOk && resp.httpCode == 200;
}

} // namespace onvif
