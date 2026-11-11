#pragma once
#include "types.hpp"
#include <charconv>
#include <cmath>
#include <map>
#include <string_view>

namespace mvdb::json {
struct Node {
  char kind = 'n';
  std::string text, raw;
  std::map<std::string, Node> fields;
  std::vector<Node> elements;
};
inline std::string quote(const std::string& text) {
  utf8_length(text);
  std::string out = "\"";
  constexpr char hex[] = "0123456789abcdef";
  for (unsigned char c : text) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 32) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += static_cast<char>(c);
    }
  }
  return out + '"';
}
class Parser {
  std::string_view input;
  size_t pos = 0;
  [[noreturn]] void fail() const { throw Error("invalid_request", "invalid JSON request"); }
  void space() { while (pos < input.size() && (input[pos]==' '||input[pos]=='\t'||input[pos]=='\r'||input[pos]=='\n')) ++pos; }
  bool eat(char c) { space(); if (pos<input.size() && input[pos]==c) {++pos; return true;} return false; }
  unsigned hex4() {
    unsigned value=0;
    for(int i=0;i<4;++i) {
      if(pos==input.size()) fail();
      unsigned char c=input[pos++]; unsigned n;
      if(c>='0'&&c<='9') n=c-'0'; else if(c>='a'&&c<='f') n=c-'a'+10;
      else if(c>='A'&&c<='F') n=c-'A'+10; else fail();
      value=(value<<4)|n;
    }
    return value;
  }
  static void utf8(std::string& out,unsigned c) {
    if(c<0x80) out+=char(c);
    else if(c<0x800) {out+=char(0xc0|(c>>6));out+=char(0x80|(c&63));}
    else if(c<0x10000) {out+=char(0xe0|(c>>12));out+=char(0x80|((c>>6)&63));out+=char(0x80|(c&63));}
    else {out+=char(0xf0|(c>>18));out+=char(0x80|((c>>12)&63));out+=char(0x80|((c>>6)&63));out+=char(0x80|(c&63));}
  }
  std::string string() {
    if(!eat('"')) fail();
    std::string out;
    while(pos<input.size()) {
      unsigned char c=input[pos++];
      if(c=='"') {utf8_length(out);return out;}
      if(c<32) fail();
      if(c!='\\') {out+=char(c);continue;}
      if(pos==input.size()) fail();
      switch(input[pos++]) {
        case '"':out+='"';break;case '\\':out+='\\';break;case '/':out+='/';break;
        case 'b':out+='\b';break;case 'f':out+='\f';break;case 'n':out+='\n';break;
        case 'r':out+='\r';break;case 't':out+='\t';break;
        case 'u': {
          unsigned c1=hex4();
          if(c1>=0xd800&&c1<=0xdbff) {
            if(pos+2>input.size()||input[pos]!='\\'||input[pos+1]!='u') fail();
            pos+=2;unsigned c2=hex4();if(c2<0xdc00||c2>0xdfff) fail();
            c1=0x10000+((c1-0xd800)<<10)+(c2-0xdc00);
          } else if(c1>=0xdc00&&c1<=0xdfff) fail();
          utf8(out,c1);break;
        }
        default:fail();
      }
    }
    fail();
  }
  Node value(unsigned depth) {
    if(depth>32) fail();
    space();size_t start=pos;if(pos==input.size()) fail();Node n;
    char c=input[pos];
    if(c=='{') {
      n.kind='{';++pos;
      if(!eat('}')) do {
        auto key=string();if(!eat(':')) fail();auto child=value(depth+1);
        if(!n.fields.emplace(std::move(key),std::move(child)).second) fail();
        if(eat('}')) break;
        if(!eat(',')) fail();
      } while(true);
    } else if(c=='[') {
      n.kind='[';++pos;
      if(!eat(']')) do {n.elements.push_back(value(depth+1));if(eat(']')) break;if(!eat(',')) fail();}while(true);
    } else if(c=='"') {n.kind='s';n.text=string();}
    else if(c=='t'||c=='f'||c=='n') {
      auto literal=c=='t'?std::string_view("true"):c=='f'?std::string_view("false"):std::string_view("null");
      if(input.substr(pos,literal.size())!=literal) fail();
      pos+=literal.size();n.kind=c;
    } else {
      n.kind='d';if(c=='-') ++pos;
      if(pos==input.size()) fail();
      if(input[pos]=='0') ++pos;
      else {if(input[pos]<'1'||input[pos]>'9') fail();while(pos<input.size()&&input[pos]>='0'&&input[pos]<='9') ++pos;}
      if(pos<input.size()&&input[pos]=='.') {++pos;size_t first=pos;while(pos<input.size()&&input[pos]>='0'&&input[pos]<='9') ++pos;if(pos==first) fail();}
      if(pos<input.size()&&(input[pos]=='e'||input[pos]=='E')) {++pos;if(pos<input.size()&&(input[pos]=='+'||input[pos]=='-')) ++pos;size_t first=pos;while(pos<input.size()&&input[pos]>='0'&&input[pos]<='9') ++pos;if(pos==first) fail();}
    }
    n.raw=std::string(input.substr(start,pos-start));return n;
  }
 public:
  explicit Parser(std::string_view bytes):input(bytes) {}
  Node parse() {auto result=value(0);space();if(pos!=input.size()) fail();return result;}
};
inline const Node& field(const Node& node,const std::string& name) {
  auto it=node.fields.find(name);if(it==node.fields.end()) throw Error("invalid_request","missing field: "+name);return it->second;
}
inline std::string string_field(const Node& node,const std::string& name) {
  const auto& item=field(node,name);if(item.kind!='s') throw Error("invalid_request","expected string: "+name);return item.text;
}
inline std::string number(double value) {
  if(!std::isfinite(value)) throw Error("numeric_error","non-finite output value");
  char buffer[64];auto r=std::to_chars(buffer,buffer+sizeof(buffer),value,std::chars_format::general,17);
  if(r.ec!=std::errc{}) throw Error("numeric_error","cannot format number");
  return std::string(buffer,r.ptr);
}
inline std::string value(const Value& cell) {
  if(auto p=std::get_if<int64_t>(&cell)) return std::to_string(*p);
  if(auto p=std::get_if<std::string>(&cell)) return quote(*p);
  if(auto p=std::get_if<double>(&cell)) return number(*p);
  std::string out="[";bool first=true;
  for(float v:std::get<Vector>(cell)){if(!first)out+=',';first=false;out+=number(v);}return out+']';
}
}
