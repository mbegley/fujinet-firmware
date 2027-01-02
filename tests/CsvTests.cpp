#include "CsvReader.h"
#include "ImportValues.h"
#include <cstdlib>
#include <iostream>
#include <limits>

#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << ": " #expr "\n"; std::abort(); } } while (0)

using namespace Csv;
using namespace Import;
using namespace std::string_literals;

namespace
{
Error discard(const Row &, Location) { return Error::None; }

Error parse(std::string_view input, Encoding encoding = Encoding::Utf8, char delimiter = ',')
{
    Reader reader(delimiter, encoding, discard);
    reader.feed(input);
    return reader.finish();
}

void chunks()
{
    const std::string data = "\xef\xbb\xbf\"é,名\",\"a\r\nb\"\"c\",\r\n1,\"\",3\r4,5,6\n7,8,9";
    for (size_t split=0; split<=data.size(); ++split)
    {
        unsigned n = 0;
        Reader reader(',',Encoding::Utf8,[&](const Row &r, Location at) {
            CHECK(r.size()==3);
            CHECK(at.record==++n);
            CHECK(at.line==(n==1 ? 1 : n+1));
            if (n==1)
            {
                CHECK(at.offset==3);
                CHECK(r[0].text=="é,名" && r[0].quoted);
                CHECK(r[1].text=="a\r\nb\"c");
                CHECK(r[2].text.empty() && !r[2].quoted);
            }
            if (n==2)
            {
                CHECK(at.offset==data.find("1,"));
                CHECK(r[1].text.empty() && r[1].quoted);
            }
            return Error::None;
        });
        CHECK(reader.feed(data.substr(0,split))==Error::None);
        CHECK(reader.feed(data.substr(split))==Error::None);
        CHECK(reader.finish()==Error::None && n==4);
        CHECK(reader.feed("x")==Error::Finished);
    }
    unsigned n = 0;
    Reader blank(';',Encoding::Utf8,[&](const Row &r, Location) {
        ++n;
        CHECK(r.size()==1 && r.front().text.empty());
        return Error::None;
    });
    for (char c : "\r\n\n\r"s)
        CHECK(blank.feed({&c,1})==Error::None);
    CHECK(blank.finish()==Error::None && n==3);
    Reader cancelled(',',Encoding::Utf8,[](const Row &,Location) { return Error::Cancelled; });
    CHECK(cancelled.feed("x\ny\n")==Error::Cancelled);
    CHECK(cancelled.finish()==Error::Cancelled);
    Reader bad(',',Encoding::Utf8,discard);
    CHECK(bad.feed("\"a\nb\"\r\nx\"")==Error::Quote);
    CHECK(bad.position().record==2 && bad.position().line==3 && bad.position().offset==8);
}

void grammar()
{
    CHECK(parse("")==Error::None);
    CHECK(parse("\xef\xbb\xbf")==Error::None);
    CHECK(parse("\xef\xbb\x80")==Error::None);
    CHECK(parse("\xef\xbb")==Error::Encoding);
    CHECK(parse("\xc0\x80")==Error::Encoding);
    CHECK(parse("\xed\xa0\x80")==Error::Encoding);
    CHECK(parse("\xf4\x90\x80\x80")==Error::Encoding);
    CHECK(parse("a\0b"s)==Error::Nul);
    CHECK(parse("\"x\" ")==Error::Quote);
    CHECK(parse("a,b\nc")==Error::Width);
    CHECK(parse("a\nb,")==Error::Width);
    CHECK(parse("a,\"b")==Error::Quote);
    CHECK(parse("a:b\n1:2",Encoding::Utf8,':')==Error::None);
    CHECK(parse("a",Encoding::Utf8,'"')==Error::Settings);
    CHECK(parse(std::string(16,','))==Error::Columns);
    CHECK(parse(std::string(15,','))==Error::None);
    CHECK(parse(std::string(maxField,'x'))==Error::None);
    CHECK(parse(std::string(maxField+1,'x'))==Error::FieldSize);
    CHECK(parse(std::string(2049,'\xff'),Encoding::Latin1)==Error::FieldSize);
    auto field = std::string(maxField,'x')+",";
    CHECK(parse(field+field+field+field)==Error::RecordSize);
    for (auto enc : {Encoding::Latin1, Encoding::Windows1252})
    {
        Reader reader(',',enc,[&](const Row &r,Location) {
            CHECK(r[0].text==(enc==Encoding::Latin1 ? "\xc2\x80é" : "€é"));
            return Error::None;
        });
        CHECK(reader.feed("\x80\xe9\n")==Error::None);
        CHECK(reader.finish()==Error::None);
    }
    for (char c : "\x81\x8d\x8f\x90\x9d"s)
        CHECK(parse({&c,1},Encoding::Windows1252)==Error::Encoding);
    CHECK(suggest("\"a,b\";c\r\n1;2",Encoding::Utf8,true).delimiter==';');
    CHECK(suggest("a,b;c\n1,2;3",Encoding::Utf8,true).ambiguous);
    CHECK(suggest("a|b\nx|\"unfinished",Encoding::Utf8,false).delimiter=='|');
    CHECK(suggest("a\tb\n1\t2",Encoding::Utf8,true).delimiter=='\t');
    constexpr size_t testLimit = 17 * 1024 * 1024;
    Reader large(',',Encoding::Utf8,discard,testLimit);
    auto block = std::string(4095,'x')+"\n";
    for (size_t i=0; i<testLimit/block.size(); ++i)
        CHECK(large.feed(block)==Error::None);
    CHECK(large.position().offset==testLimit);
    CHECK(large.feed("x")==Error::FileSize);
}

void values()
{
    Rule rule;
    auto read = [&](std::string text, bool quoted=false) { return convert({text,quoted},rule); };
    CHECK(std::holds_alternative<std::monostate>(read("")));
    CHECK(std::get<std::string>(read("",true)).empty());
    CHECK(std::get<std::string>(read("007"))=="007");
    rule.nullTokens={"NULL","N/A"};
    CHECK(std::holds_alternative<std::monostate>(read("NULL")));
    CHECK(std::get<std::string>(read("NULL",true))=="NULL");
    rule.trim=true;
    rule.letters=LetterCase::Upper;
    rule.mapToNull={"EMPTY"};
    CHECK(std::get<std::string>(read(" éa "))=="éA");
    CHECK(std::holds_alternative<std::monostate>(read(" empty ",true)));
    rule={};
    rule.type=Type::Integer;
    CHECK(std::get<int64_t>(read("-9223372036854775808"))==std::numeric_limits<int64_t>::min());
    CHECK(std::get<int64_t>(read("9223372036854775807"))==std::numeric_limits<int64_t>::max());
    for (auto s : {"9223372036854775808"," 1","01","-0","1.2","+1","1e2"})
        CHECK(std::get<Invalid>(read(s))==Invalid::Number);
    rule.format=Format::PaddedInteger;
    CHECK(std::get<int64_t>(read("007"))==7);
    rule.format=Format::YesNo;
    rule.letters=LetterCase::Lower;
    CHECK(std::get<int64_t>(read("YES"))==1 && std::get<int64_t>(read("No"))==0);
    CHECK(std::get<Invalid>(read("maybe"))==Invalid::Boolean);
    rule.format=Format::TrueFalse;
    CHECK(std::get<int64_t>(read("False"))==0);
    rule={};
    rule.format=Format::DayFirst;
    CHECK(std::get<std::string>(read("29/02/2000"))=="2000-02-29");
    CHECK(std::get<Invalid>(read("29/02/1900"))==Invalid::Date);
    rule.format=Format::MonthFirst;
    CHECK(std::get<std::string>(read("03/04/2026"))=="2026-03-04");
    rule={};
    rule.type=Type::Real;
    CHECK(std::get<double>(read("12.50"))==12.5);
    CHECK(std::get<double>(read("5e-324"))>0);
    for (auto s : {"1e-999","1e999","NaN","Inf","1.","-","9007199254740993","1,23","1e2.3"})
        CHECK(std::get<Invalid>(read(s))==Invalid::Number);
    rule.format=Format::DecimalComma;
    CHECK(std::get<double>(read("12,50"))==12.5);
    CHECK(std::get<Invalid>(read("1.234,5"))==Invalid::Number);
}

void samples()
{
    Sample plain(false,{"NA"});
    Reader simple(',',Encoding::Utf8,[&](const Row &r,Location at) { return plain.observe(r,at); });
    CHECK(simple.feed("1,1,1,9007199254740993\nNA,\"NA\",,bad")==Error::None);
    CHECK(simple.finish()==Error::None);
    CHECK(plain.columns()[0].name=="column_1" && plain.columns()[0].type==Type::Integer);
    CHECK(plain.columns()[1].type==Type::Text && plain.columns()[2].type==Type::Text);
    CHECK(plain.columns()[3].type==Type::Text);
    Sample headerOnly(true);
    CHECK(headerOnly.observe({{"Title"},{"Title"}},{})==Error::None);
    CHECK(headerOnly.columns()[1].name=="title_2" && !headerOnly.sampled());
    Sample sample(true);
    Reader reader(',',Encoding::Utf8,[&](const Row &r,Location at) { return sample.observe(r,at); });
    CHECK(reader.feed("Book Title,ISBN-13,Price ($),,ID,id,age,mixed,reverse\n")==Error::None);
    for (int i=0; i<101; ++i)
    {
        auto row = std::string(79,'A')+"名,123,12.50,,01,1,"+(i==100?"late":"42")+
                   (i==0?",9007199254740993,1.5\n":",1.5,9007199254740993\n");
        for (char c : row)
            CHECK(reader.feed({&c,1})==Error::None);
    }
    CHECK(reader.finish()==Error::None);
    CHECK(sample.sampled()==100 && sample.preview().size()==10);
    CHECK(sample.preview()[0][0].truncated && sample.preview()[0][0].text.size()==79);
    const auto &cols = sample.columns();
    CHECK(cols[0].name=="book_title" && cols[1].name=="isbn_13" && cols[2].name=="price");
    CHECK(cols[3].name=="column_4" && cols[3].observed==0);
    CHECK(cols[4].name=="source_id" && cols[5].name=="source_id_2");
    CHECK(cols[1].type==Type::Text && cols[2].type==Type::Real && cols[6].type==Type::Integer);
    CHECK(cols[7].type==Type::Text && cols[8].type==Type::Text);
}
}

int main()
{
    chunks();
    grammar();
    values();
    samples();
    std::cout << "CSV checks passed\n";
}
