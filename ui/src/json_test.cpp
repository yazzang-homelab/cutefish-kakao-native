#include "base64.h"
#include "json.h"
#include "models.h"

#include <cassert>
#include <iostream>

using namespace cutefish_kakao;

int main()
{
    // 1. 64-bit integer precision (> 2^53) + Korean UTF-8 + Emoji surrogate pairs
    const std::string raw =
        R"({"chatId":9007199254740999,"logId":4123456789012345678,"text":"안녕하세요\n\t\"테스트\" \uD83D\uDE80","flags":[true,false,null,3.5]})";
    Json parsed;
    assert(Json::parse(raw, parsed));
    assert(parsed.at("chatId").asInt64() == 9007199254740999LL);
    assert(parsed.at("logId").asInt64() == 4123456789012345678LL);
    assert(parsed.at("text").asString() == "안녕하세요\n\t\"테스트\" 🚀");
    assert(parsed.at("flags").asArray().size() == 4);
    assert(parsed.at("flags").asArray()[0].asBool() == true);
    assert(parsed.at("flags").asArray()[1].asBool() == false);
    assert(parsed.at("flags").asArray()[2].isNull());

    // 2. Roundtrip serialize -> parse
    Json obj = Json::object();
    obj.set("cmd", "send_text");
    obj.set("chat_id", int64_t(9007199254740999LL));
    obj.set("text", "한글 줄바꿈\n\"인용\" 완료!");
    const std::string dumped = obj.dump();
    Json rt;
    assert(Json::parse(dumped, rt));
    assert(rt.at("chat_id").asInt64() == 9007199254740999LL);
    assert(rt.at("text").asString() == "한글 줄바꿈\n\"인용\" 완료!");

    // 3. Base64 encode/decode roundtrip
    {
        const std::string samples[] = {"", "a", "ab", "abc", std::string("hi\0\xff", 4), "안녕하세요"};
        for (const auto& s : samples) {
            std::string enc = base64Encode(s);
            std::string dec;
            assert(base64Decode(enc, dec));
            assert(dec == s);
        }
        assert(base64Encode("Man") == "TWFu");
        assert(base64Encode("Ma") == "TWE=");
        assert(base64Encode("M") == "TQ==");
        std::string bad;
        assert(!base64Decode("A", bad));
        assert(!base64Decode("A==B", bad));
    }

    // 4. Media & KakaoLink attachment parsing
    {
        ChatMessage m2;
        m2.msgType = 2;
        m2.attachment = R"({"k":"a/i.png","w":220,"h":220,"s":52780,"mt":"image/png","url":"https://talk.kakaocdn.net/dna/o","thumbnailUrl":"https://talk.kakaocdn.net/dna/t"})";
        auto items2 = extractMediaEntries(m2);
        assert(items2.size() == 1);
        assert(items2[0].url == "https://talk.kakaocdn.net/dna/o");
        assert(items2[0].thumbnailUrl == "https://talk.kakaocdn.net/dna/t");
        assert(items2[0].ext == "png");
        assert(items2[0].width == 220 && items2[0].height == 220);

        ChatMessage m27;
        m27.msgType = 27;
        m27.attachment = R"({"kl":["k1","k2"],"wl":[800,1000],"hl":[600,750],"mtl":["image/jpeg","image/png"],"imageUrls":["https://talk.kakaocdn.net/dna/1","https://talk.kakaocdn.net/dna/2"],"thumbnailUrls":["https://talk.kakaocdn.net/dna/t1","https://talk.kakaocdn.net/dna/t2"]})";
        auto items27 = extractMediaEntries(m27);
        assert(items27.size() == 2);
        assert(items27[0].ext == "jpg");
        assert(items27[1].ext == "png");

        ChatMessage m20;
        m20.msgType = 20;
        m20.attachment = R"({"path":"4407130.emot_011.webp","alt":"이모티콘"})";
        auto items20 = extractMediaEntries(m20);
        assert(items20.size() == 1);
        assert(items20[0].url == "https://item.kakaocdn.net/dw/4407130.emot_011.webp");
        assert(items20[0].ext == "webp");

        ChatMessage m71;
        m71.msgType = 71;
        m71.attachment = R"({"P":{"SNM":"카카오계정"},"C":{"TI":{"TD":{"T":"로그인 알림","D":"세부 설명"}},"BUL":[{"BU":{"T":"확인"},"L":{"LPC":"https://accounts.kakao.com/test"}}]}})";
        auto card = extractKakaoLinkCard(m71);
        assert(card.has_value());
        assert(card->serviceName == "카카오계정");
        assert(card->title == "로그인 알림");
        assert(card->description == "세부 설명");
        assert(card->buttons.size() == 1);
        assert(card->buttons[0].url == "https://accounts.kakao.com/test");

        assert(extractFirstHttpUrl("여기 봐 https://example.com/a?x=1).") == "https://example.com/a?x=1");
    }

    // 5. Drag-and-drop payload parsing
    {
        auto uriPaths = parseDroppedFilePaths(
            "text/uri-list",
            "# comment\r\nfile:///tmp/%ED%95%9C%EA%B8%80%20%ED%8C%8C%EC%9D%BC.pptx\r\n\r\nhttps://example.com/ignore\r\nfile://localhost/var/tmp/test.png\r\n");
        assert(uriPaths.size() == 2);
        assert(uriPaths[0] == "/tmp/한글 파일.pptx");
        assert(uriPaths[1] == "/var/tmp/test.png");

        auto gnomePaths = parseDroppedFilePaths(
            "x-special/gnome-copied-files",
            "copy\nfile:///tmp/a.png\nfile:///tmp/b%20c.pdf\n");
        assert(gnomePaths.size() == 2);
        assert(gnomePaths[0] == "/tmp/a.png");
        assert(gnomePaths[1] == "/tmp/b c.pdf");

        const std::string utf8Url = "file:///tmp/moz.pptx\nLabelTitle\nfile:///tmp/second.png\nSecondTitle";
        std::string utf16;
        utf16.push_back('\xFF');
        utf16.push_back('\xFE');
        for (unsigned char ch : utf8Url) {
            utf16.push_back(static_cast<char>(ch));
            utf16.push_back('\0');
        }
        auto mozPaths = parseDroppedFilePaths("text/x-moz-url", utf16);
        assert(mozPaths.size() == 2);
        assert(mozPaths[0] == "/tmp/moz.pptx");
        assert(mozPaths[1] == "/tmp/second.png");
    }

    // 6. Compact send_file JSON serialization roundtrip
    {
        const std::string specialName = "한글 파일 \"따옴표\"\\경로.pptx";
        const std::string payload = "PK\x03\x04\x00\x01binary\xff";
        const std::string b64 = base64Encode(payload);
        const int64_t chatId = 9007199254740999LL;

        std::string jsonLine;
        const std::string encodedFileName = Json(specialName).dump();
        const std::string chatIdStr = std::to_string(chatId);
        jsonLine.reserve(b64.size() + encodedFileName.size() + chatIdStr.size() + 64);
        jsonLine += "{\"cmd\":\"send_file\",\"chat_id\":";
        jsonLine += chatIdStr;
        jsonLine += ",\"file_name\":";
        jsonLine += encodedFileName;
        jsonLine += ",\"data_base64\":\"";
        jsonLine += b64;
        jsonLine += "\"}";

        Json parsedCmd;
        assert(Json::parse(jsonLine, parsedCmd));
        assert(parsedCmd.at("cmd").asString() == "send_file");
        assert(parsedCmd.at("chat_id").asInt64() == chatId);
        assert(parsedCmd.at("file_name").asString() == specialName);
        std::string decoded;
        assert(base64Decode(parsedCmd.at("data_base64").asString(), decoded));
        assert(decoded == payload);
    }

    std::cout << "json_test PASSED\n";
    return 0;
}
