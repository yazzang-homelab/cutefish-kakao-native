#include "json.h"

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

    std::cout << "json_test PASSED\n";
    return 0;
}
