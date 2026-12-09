#include "s3_client.hh"

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <vector>

namespace {

struct CurlResponse {
    long status = 0;
    std::string body;
};

size_t curl_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

std::string sha256_hex(const std::string& data) {
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    EVP_Digest(data.data(), data.size(), hash, &len, EVP_sha256(), nullptr);
    std::ostringstream oss;
    for (unsigned int i = 0; i < len; ++i) {
        oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
    }
    return oss.str();
}

std::string hmac_sha256_raw(const std::string& key, const std::string& data) {
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
         reinterpret_cast<const unsigned char*>(data.data()),
         static_cast<int>(data.size()), out, &len);
    return std::string(reinterpret_cast<char*>(out), len);
}

std::string hmac_sha256_hex(const std::string& key, const std::string& data) {
    return sha256_hex(hmac_sha256_raw(key, data));
}

std::string url_encode(const std::string& value, bool encode_slash) {
    std::ostringstream escaped;
    escaped.fill('0');
    escaped << std::hex;
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' ||
            (!encode_slash && c == '/')) {
            escaped << c;
        } else {
            escaped << '%' << std::setw(2) << static_cast<int>(c);
        }
    }
    return escaped.str();
}

std::string amz_date_now() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y%m%dT%H%M%SZ", &tm);
    return buf;
}

std::string date_stamp(const std::string& amz_date) {
    return amz_date.substr(0, 8);
}

struct AwsCredentials {
    std::string access_key;
    std::string secret_key;
    std::string session_token;
    std::string region;
    std::string endpoint;
    bool path_style = false;
};

bool load_credentials(AwsCredentials& creds) {
    const char* access = std::getenv("AWS_ACCESS_KEY_ID");
    const char* secret = std::getenv("AWS_SECRET_ACCESS_KEY");
    const char* region = std::getenv("AWS_REGION");
    if (!region) {
        region = std::getenv("AWS_DEFAULT_REGION");
    }
    const char* endpoint = std::getenv("AWS_ENDPOINT_URL");
    const char* session = std::getenv("AWS_SESSION_TOKEN");
    const char* path_style = std::getenv("AWS_S3_FORCE_PATH_STYLE");

    if (!access || !secret) {
        return false;
    }

    creds.access_key = access;
    creds.secret_key = secret;
    creds.region = region ? region : "us-east-1";
    creds.endpoint = endpoint ? endpoint : ("s3." + creds.region + ".amazonaws.com");
    creds.session_token = session ? session : "";
    creds.path_style = path_style && std::string(path_style) == "1";
    return true;
}

std::string canonical_uri(const S3Location& loc, const AwsCredentials& creds) {
    if (creds.path_style) {
        return "/" + loc.bucket + "/" + url_encode(loc.key, false);
    }
    return "/" + url_encode(loc.key, false);
}

std::string host_header(const S3Location& loc, const AwsCredentials& creds) {
    if (creds.path_style) {
        return creds.endpoint;
    }
    return loc.bucket + "." + creds.endpoint;
}

std::string sign_request(const std::string& method,
                         const S3Location& loc,
                         const AwsCredentials& creds,
                         const std::string& payload_hash,
                         const std::string& amz_date,
                         const std::string& extra_headers = "") {
    const std::string date = date_stamp(amz_date);
    const std::string host = host_header(loc, creds);
    const std::string canonical_request =
        method + "\n" + canonical_uri(loc, creds) + "\n\n" +
        "host:" + host + "\n" +
        "x-amz-content-sha256:" + payload_hash + "\n" +
        "x-amz-date:" + amz_date + "\n" +
        extra_headers +
        "\nhost;x-amz-content-sha256;x-amz-date\n" + payload_hash;

    const std::string scope = date + "/" + creds.region + "/s3/aws4_request";
    const std::string string_to_sign =
        "AWS4-HMAC-SHA256\n" + amz_date + "\n" + scope + "\n" +
        sha256_hex(canonical_request);

    const std::string k_date = hmac_sha256_raw("AWS4" + creds.secret_key, date);
    const std::string k_region = hmac_sha256_raw(k_date, creds.region);
    const std::string k_service = hmac_sha256_raw(k_region, "s3");
    const std::string k_signing = hmac_sha256_raw(k_service, "aws4_request");
    const std::string signature = hmac_sha256_hex(k_signing, string_to_sign);

    return "AWS4-HMAC-SHA256 Credential=" + creds.access_key + "/" + scope +
           ", SignedHeaders=host;x-amz-content-sha256;x-amz-date, Signature=" + signature;
}

bool perform_request(const std::string& method,
                     const S3Location& loc,
                     const std::string& query,
                     const std::string& body,
                     const std::vector<std::string>& extra_header_lines,
                     CurlResponse& response) {
    AwsCredentials creds;
    if (!load_credentials(creds)) {
        std::cerr << "S3 credentials missing (set AWS_ACCESS_KEY_ID / AWS_SECRET_ACCESS_KEY)\n";
        return false;
    }

    const std::string amz_date = amz_date_now();
    const std::string payload_hash = sha256_hex(body);
    std::string extra_canonical;
    for (const auto& line : extra_header_lines) {
        extra_canonical += line + "\n";
    }

    const std::string authorization =
        sign_request(method, loc, creds, payload_hash, amz_date, extra_canonical);

    std::string url = "https://" + host_header(loc, creds) + canonical_uri(loc, creds);
    if (!query.empty()) {
        url += "?" + query;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        return false;
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("Host: " + host_header(loc, creds)).c_str());
    headers = curl_slist_append(headers, ("x-amz-date: " + amz_date).c_str());
    headers = curl_slist_append(
        headers, ("x-amz-content-sha256: " + payload_hash).c_str());
    headers = curl_slist_append(headers, ("Authorization: " + authorization).c_str());
    for (const auto& line : extra_header_lines) {
        headers = curl_slist_append(headers, line.c_str());
    }
    if (!creds.session_token.empty()) {
        headers = curl_slist_append(
            headers, ("x-amz-security-token: " + creds.session_token).c_str());
    }

    response.body.clear();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.body);
    if (!body.empty()) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    }

    CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return rc == CURLE_OK;
}

struct StreamUploadContext {
    S3StreamReadFn read_fn;
};

size_t curl_upload_read_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<StreamUploadContext*>(userdata);
    if (!ctx || !ctx->read_fn) {
        return 0;
    }
    return ctx->read_fn(ptr, size * nmemb);
}

bool perform_upload_stream(const S3Location& loc,
                           uint64_t content_length,
                           const S3StreamReadFn& read_fn,
                           CurlResponse& response) {
    AwsCredentials creds;
    if (!load_credentials(creds)) {
        std::cerr << "S3 credentials missing (set AWS_ACCESS_KEY_ID / AWS_SECRET_ACCESS_KEY)\n";
        return false;
    }

    const std::string amz_date = amz_date_now();
    const std::string payload_hash = "UNSIGNED-PAYLOAD";
    const std::string authorization =
        sign_request("PUT", loc, creds, payload_hash, amz_date);

    std::string url = "https://" + host_header(loc, creds) + canonical_uri(loc, creds);

    CURL* curl = curl_easy_init();
    if (!curl) {
        return false;
    }

    StreamUploadContext upload_ctx{read_fn};

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("Host: " + host_header(loc, creds)).c_str());
    headers = curl_slist_append(headers, ("x-amz-date: " + amz_date).c_str());
    headers = curl_slist_append(headers, "x-amz-content-sha256: UNSIGNED-PAYLOAD");
    headers = curl_slist_append(headers, ("Authorization: " + authorization).c_str());
    if (!creds.session_token.empty()) {
        headers = curl_slist_append(
            headers, ("x-amz-security-token: " + creds.session_token).c_str());
    }

    response.body.clear();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, curl_upload_read_cb);
    curl_easy_setopt(curl, CURLOPT_READDATA, &upload_ctx);
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(content_length));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.body);

    CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return rc == CURLE_OK;
}

}  // namespace

bool s3_storage_available() {
#ifdef HAVE_S3_STORAGE
    return true;
#else
    return false;
#endif
}

bool s3_parse_uri(const std::string& uri, S3Location& out) {
    if (uri.rfind("s3://", 0) != 0) {
        return false;
    }

    const std::string rest = uri.substr(5);
    const auto slash = rest.find('/');
    if (slash == std::string::npos) {
        out.bucket = rest;
        out.key.clear();
    } else {
        out.bucket = rest.substr(0, slash);
        out.key = rest.substr(slash + 1);
    }
    while (!out.key.empty() && out.key.front() == '/') {
        out.key.erase(out.key.begin());
    }

    AwsCredentials creds;
    if (load_credentials(creds)) {
        out.region = creds.region;
        out.endpoint = creds.endpoint;
        out.path_style = creds.path_style;
    } else {
        out.region = "us-east-1";
        out.endpoint = "s3.us-east-1.amazonaws.com";
        out.path_style = false;
    }
    return !out.bucket.empty();
}

S3Location s3_child_location(const S3Location& base, const std::string& relative_key) {
    S3Location out = base;
    if (relative_key.empty()) {
        return out;
    }
    std::string rel = relative_key;
    while (!rel.empty() && rel.front() == '/') {
        rel.erase(rel.begin());
    }
    if (out.key.empty()) {
        out.key = rel;
    } else {
        if (out.key.back() != '/') {
            out.key += '/';
        }
        out.key += rel;
    }
    return out;
}

bool s3_object_exists(const S3Location& loc) {
    CurlResponse response;
    if (!perform_request("HEAD", loc, "", "", {}, response)) {
        return false;
    }
    return response.status == 200;
}

bool s3_delete_object(const S3Location& loc) {
    CurlResponse response;
    if (!perform_request("DELETE", loc, "", "", {}, response)) {
        return false;
    }
    return response.status == 204 || response.status == 200;
}

bool s3_read_object(const S3Location& loc, std::string& out) {
    CurlResponse response;
    if (!perform_request("GET", loc, "", "", {}, response)) {
        return false;
    }
    if (response.status != 200) {
        return false;
    }
    out = std::move(response.body);
    return true;
}

bool s3_read_object_range(const S3Location& loc, int64_t offset, int64_t length, std::string& out) {
    std::ostringstream range;
    range << "bytes=" << offset << "-" << (offset + length - 1);
    const std::string range_header = "Range: " + range.str();

    CurlResponse response;
    if (!perform_request("GET", loc, "", "", {range_header}, response)) {
        return false;
    }
    if (response.status != 206 && response.status != 200) {
        return false;
    }
    out = std::move(response.body);
    return true;
}

bool s3_write_object(const S3Location& loc, const std::string& data) {
    CurlResponse response;
    if (!perform_request("PUT", loc, "", data, {}, response)) {
        return false;
    }
    return response.status == 200;
}

bool s3_upload_stream(const S3Location& loc, uint64_t content_length, const S3StreamReadFn& read_fn) {
    CurlResponse response;
    if (!perform_upload_stream(loc, content_length, read_fn, response)) {
        return false;
    }
    return response.status == 200;
}

namespace {

std::optional<uint64_t> parse_xml_size_after(const std::string& body, size_t key_end) {
    const size_t size_pos = body.find("<Size>", key_end);
    if (size_pos == std::string::npos) {
        return std::nullopt;
    }
    const size_t size_end = body.find("</Size>", size_pos);
    if (size_end == std::string::npos) {
        return std::nullopt;
    }
    const std::string value = body.substr(size_pos + 6, size_end - (size_pos + 6));
    try {
        return std::stoull(value);
    } catch (...) {
        return std::nullopt;
    }
}

}  // namespace

bool s3_list_objects_recursive(const S3Location& loc, std::vector<S3ObjectInfo>& objects) {
    objects.clear();
    std::string list_prefix = loc.key;
    if (!list_prefix.empty() && list_prefix.back() != '/') {
        list_prefix += '/';
    }

    S3Location bucket_loc = loc;
    bucket_loc.key.clear();

    std::string token;
    do {
        std::string query = "list-type=2";
        if (!list_prefix.empty()) {
            query += "&prefix=" + url_encode(list_prefix, true);
        }
        if (!token.empty()) {
            query += "&continuation-token=" + url_encode(token, true);
        }

        CurlResponse response;
        if (!perform_request("GET", bucket_loc, query, "", {}, response) || response.status != 200) {
            return false;
        }

        size_t pos = 0;
        while ((pos = response.body.find("<Key>", pos)) != std::string::npos) {
            const size_t end = response.body.find("</Key>", pos);
            if (end == std::string::npos) {
                break;
            }
            const std::string key = response.body.substr(pos + 5, end - (pos + 5));
            pos = end + 6;

            if (key.empty()) {
                continue;
            }
            if (!list_prefix.empty() && key.rfind(list_prefix, 0) != 0) {
                continue;
            }
            if (!key.empty() && key.back() == '/') {
                continue;
            }

            std::string rel = list_prefix.empty() ? key : key.substr(list_prefix.size());
            if (rel.empty()) {
                continue;
            }

            S3ObjectInfo info;
            info.key = rel;
            if (auto size = parse_xml_size_after(response.body, end)) {
                info.size = *size;
            }
            objects.push_back(std::move(info));
        }

        token.clear();
        const std::string ct = "<NextContinuationToken>";
        const size_t ct_pos = response.body.find(ct);
        if (ct_pos != std::string::npos) {
            const size_t ct_end = response.body.find("</NextContinuationToken>", ct_pos);
            if (ct_end != std::string::npos) {
                token = response.body.substr(ct_pos + ct.size(), ct_end - (ct_pos + ct.size()));
            }
        }
        if (token.empty()) {
            break;
        }
    } while (true);

    std::sort(objects.begin(), objects.end(),
              [](const S3ObjectInfo& a, const S3ObjectInfo& b) { return a.key < b.key; });
    return true;
}

bool s3_list_prefix(const S3Location& loc, std::vector<std::string>& basenames) {
    basenames.clear();
    std::string prefix = loc.key;
    if (!prefix.empty() && prefix.back() != '/') {
        prefix += '/';
    }

    std::string token;
    do {
        std::string query = "list-type=2&prefix=" + url_encode(prefix, true);
        if (!token.empty()) {
            query += "&continuation-token=" + url_encode(token, true);
        }

        CurlResponse response;
        if (!perform_request("GET", loc, query, "", {}, response) || response.status != 200) {
            return false;
        }

        size_t pos = 0;
        while ((pos = response.body.find("<Key>", pos)) != std::string::npos) {
            const size_t end = response.body.find("</Key>", pos);
            if (end == std::string::npos) {
                break;
            }
            const std::string key =
                response.body.substr(pos + 5, end - (pos + 5));
            pos = end + 6;
            if (key.size() <= prefix.size()) {
                continue;
            }
            std::string rel = key.substr(prefix.size());
            const size_t slash = rel.find('/');
            if (slash == std::string::npos) {
                basenames.push_back(rel);
            } else if (slash > 0) {
                basenames.push_back(rel.substr(0, slash));
            }
        }

        token.clear();
        const std::string ct = "<NextContinuationToken>";
        const size_t ct_pos = response.body.find(ct);
        if (ct_pos != std::string::npos) {
            const size_t ct_end = response.body.find("</NextContinuationToken>", ct_pos);
            if (ct_end != std::string::npos) {
                token = response.body.substr(ct_pos + ct.size(), ct_end - (ct_pos + ct.size()));
            }
        }
        if (token.empty()) {
            break;
        }
    } while (true);

    std::sort(basenames.begin(), basenames.end());
    basenames.erase(std::unique(basenames.begin(), basenames.end()), basenames.end());
    return true;
}
