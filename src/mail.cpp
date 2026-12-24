#include "mail.h"
#include "spdlog/spdlog.h"

#include <unistd.h>

extern bool debugflag;

namespace mail {

// Internal callback for curl
static size_t readEmailCallback(void* ptr, size_t size, size_t nmemb, void* userp) {
    EmailData* emailData = static_cast<EmailData*>(userp);

    size_t available = emailData->content.length() - emailData->index;
    if (available == 0) {
        return 0;
    }

    size_t to_copy = std::min(available, size * nmemb);
    memcpy(ptr, emailData->content.c_str() + emailData->index, to_copy);
    emailData->index += to_copy;

    return to_copy;
}

void initCurl() { curl_global_init(CURL_GLOBAL_DEFAULT); }

void cleanupCurl() { curl_global_cleanup(); }

bool sendCurl(const std::string& smtpUrl, const std::string& mail_from, std::vector<std::string>& mail_to,
              const std::string& completeMail) {
    CURL* curl;
    CURLcode res = CURLE_OK;

    curl = curl_easy_init();
    if (!curl) {
        if (debugflag)
            spdlog::debug("Failed to initialize curl");
        return false;
    }

    EmailData emailData(completeMail);

    curl_easy_setopt(curl, CURLOPT_URL, smtpUrl.c_str());

    struct curl_slist* recipients = nullptr;
    for (const auto& mailaddress : mail_to) {
        recipients = curl_slist_append(recipients, mailaddress.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_MAIL_RCPT, recipients);
    curl_easy_setopt(curl, CURLOPT_MAIL_FROM, mail_from.c_str());

    curl_easy_setopt(curl, CURLOPT_READFUNCTION, readEmailCallback);
    curl_easy_setopt(curl, CURLOPT_READDATA, &emailData);
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);

    if (debugflag) {
        curl_easy_setopt(curl, CURLOPT_VERBOSE, 1L);
    }

    res = curl_easy_perform(curl);

    if (debugflag) {
        if (res == CURLE_OK) {
            spdlog::debug("Email sent successfully");
        } else {
            spdlog::debug("curl_easy_perform() failed: {}", curl_easy_strerror(res));
        }
    }

    curl_slist_free_all(recipients);
    curl_easy_cleanup(curl);

    return (res == CURLE_OK);
}

std::string generateMailDateFormat(const time_t time) {
    // generous buffer: far-future years and localized names must not make strftime run out of space
    char timeString[128];
    struct tm tm_buf = {};
    // both calls can fail (EOVERFLOW for extreme timestamps / result does not fit); never read the
    // buffer then, and never invent a date, as callers print this in subject and body of mails
    if (localtime_r(&time, &tm_buf) == nullptr ||
        std::strftime(timeString, sizeof(timeString), "%a, %d %h %Y %X %z", &tm_buf) == 0) {
        spdlog::warn("could not format timestamp {} as mail date", time);
        return "(date out of range)";
    }
    return std::string(timeString);
}

std::string generateMessageID(const std::string& domain) {
    auto now = std::time(nullptr);
    auto pid = getpid();

    std::hash<std::string> hasher;
    std::string unique_string = std::to_string(now) + std::to_string(pid) + std::to_string(rand());
    auto hash = hasher(unique_string);

    return fmt::format("{}.{}.{}@{}", now, pid, hash, domain);
}

std::string generateToHeader(std::vector<std::string> mail_to) {
    std::string to_header;
    for (size_t i = 0; i < mail_to.size(); ++i) {
        if (i > 0)
            to_header += ", ";
        to_header += mail_to[i];
    }
    return to_header;
}

} // namespace mail

namespace mail {

// MCW: parse the nightly "user address" map; bad lines are skipped
UserMailMap parseUserMailMap(const std::string& content) {
    UserMailMap map;
    size_t pos = 0;
    while (pos <= content.size()) {
        size_t end = content.find('\n', pos);
        if (end == std::string::npos)
            end = content.size();
        std::string line = content.substr(pos, end - pos);
        pos = end + 1;
        auto hash = line.find('#');
        if (hash != std::string::npos)
            line.erase(hash);
        const char* ws = " \t\r";
        auto b = line.find_first_not_of(ws);
        if (b == std::string::npos)
            continue;
        auto e = line.find_first_of(ws, b);
        if (e == std::string::npos)
            continue;
        auto b2 = line.find_first_not_of(ws, e);
        if (b2 == std::string::npos)
            continue;
        auto e2 = line.find_first_of(ws, b2);
        std::string user = line.substr(b, e - b);
        std::string addr = line.substr(b2, e2 == std::string::npos ? std::string::npos : e2 - b2);
        // plain addr-spec only: one '@', text on both sides, no header/list characters
        auto at = addr.find('@');
        if (at == std::string::npos || at == 0 || at + 1 >= addr.size() ||
            addr.find('@', at + 1) != std::string::npos || addr.find_first_of("<>,;:\"()[]\\") != std::string::npos)
            continue;
        map[user] = addr;
    }
    return map;
}

// MCW: see mail.h
std::string resolveRecipient(const std::string& stored, const std::string& owner, const UserMailMap& map) {
    if (stored.find('@') != std::string::npos)
        return stored;
    if (auto it = map.find(owner); !owner.empty() && it != map.end())
        return it->second;
    if (auto it = map.find(stored); !stored.empty() && it != map.end())
        return it->second;
    // nothing stored (no -r/-m at allocation, e.g. a reminderdefault reminder) and not in
    // the map: mail the owner's local account, as the admin guide promises
    if (stored.empty())
        return owner;
    return stored;
}

// MCW: escape text, keep the width of runs of spaces (the line can still wrap at the last one)
static std::string htmlText(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); i++) {
        const char c = text[i];
        if (c == '&')
            out += "&amp;";
        else if (c == '<')
            out += "&lt;";
        else if (c == '>')
            out += "&gt;";
        else if (c == '"')
            out += "&quot;";
        else if (c == ' ' && i + 1 < text.size() && text[i + 1] == ' ')
            out += "&nbsp;";
        else
            out += c;
    }
    return out;
}

// MCW: see mail.h
std::string textToHtml(const std::string& text) {
    std::string out = "<html><body><div style=\"font-family:Calibri,Arial,sans-serif;font-size:11pt\">\r\n";
    std::string body = text;
    body.erase(body.find_last_not_of(" \r\n") + 1);
    size_t pos = 0;
    while (pos <= body.size()) {
        size_t end = body.find('\n', pos);
        const bool last = end == std::string::npos;
        if (last)
            end = body.size();
        std::string line = body.substr(pos, end - pos);
        pos = end + 1;
        line.erase(line.find_last_not_of(" \r") + 1);
        const size_t lead = std::min(line.find_first_not_of(' '), line.size());
        const std::string rest = line.substr(lead);

        std::string html;
        for (size_t i = 0; i < lead; i++)
            html += "&nbsp;";
        size_t from = 0;
        while (from < rest.size()) {
            const size_t url = std::min(rest.find("https://", from), rest.find("http://", from));
            if (url == std::string::npos) {
                html += htmlText(rest.substr(from));
                break;
            }
            size_t stop = std::min(rest.find_first_of(" <>\"'", url), rest.size());
            stop = rest.find_last_not_of(".,;:!?)", stop - 1) + 1;
            const std::string link = htmlText(rest.substr(url, stop - url));
            html += htmlText(rest.substr(from, url - from));
            html += "<a href=\"" + link + "\">" + link + "</a>";
            from = stop;
        }
        if (lead >= 2 || rest.find("  ") != std::string::npos) {
            html = "<span style=\"font-family:Consolas,'Courier New',monospace;font-size:10pt\">" + html + "</span>";
        } else if (rest.size() > 2 && rest.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != std::string::npos &&
                   rest.find_first_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos) {
            html = "<b>" + html + "</b>";
        }
        out += html + (last ? "\r\n" : "<br>\r\n");
        if (last)
            break;
    }
    return out + "</div></body></html>\r\n";
}

// MCW: see mail.h
std::string addHtmlCopy(const std::string& mail) {
    const std::string CRLF = "\r\n";
    const std::string mixed = "Content-Type: multipart/mixed; boundary=";
    const size_t type = mail.find(CRLF + mixed);
    const size_t headerend = mail.find(CRLF + CRLF);
    if (type == std::string::npos || headerend == std::string::npos || type > headerend)
        return mail;
    const size_t bstart = type + CRLF.size() + mixed.size();
    const std::string boundary = mail.substr(bstart, mail.find(CRLF, bstart) - bstart);
    const std::string open = "--" + boundary + CRLF;
    const std::string close = "--" + boundary + "--";
    const size_t part = mail.find(CRLF + open, headerend);
    const size_t end = mail.find(CRLF + close, headerend);
    if (boundary.empty() || part == std::string::npos || end == std::string::npos ||
        mail.find(CRLF + open, part + CRLF.size()) != std::string::npos)
        return mail;
    const size_t partstart = part + CRLF.size() + open.size();
    const size_t text = mail.find(CRLF + CRLF, partstart);
    if (mail.compare(partstart, 24, "Content-Type: text/plain") != 0 || text == std::string::npos || text > end)
        return mail;

    std::string out = mail.substr(0, type + CRLF.size()) + "Content-Type: multipart/alternative; boundary=" + boundary +
                      mail.substr(bstart + boundary.size(), end + CRLF.size() - bstart - boundary.size());
    out += open + "Content-Type: text/html; charset=UTF-8" + CRLF + "Content-Transfer-Encoding: 7bit" + CRLF + CRLF;
    out += textToHtml(mail.substr(text + 2 * CRLF.size(), end - text - 2 * CRLF.size()));
    return out + CRLF + mail.substr(end + CRLF.size());
}

} // namespace mail
