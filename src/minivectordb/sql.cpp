#include "types.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <set>
#include <string_view>

namespace mvdb {
namespace {
enum class TokenKind { Word, Identifier, Number, String, Symbol, End };
struct Token {TokenKind kind;std::string text;};
std::string lower(std::string text) {
  for(char& c:text)if(c>='A'&&c<='Z')c=char(c-'A'+'a');
  return text;
}
[[noreturn]] void syntax(const std::string& text) {throw Error("unsupported_sql",text);}
class Lexer {
  const std::string& source;
  size_t position=0;
 public:
  explicit Lexer(const std::string& sql):source(sql){}
  Token next() {
    for(;;) {
      while(position<source.size()&&(source[position]==' '||source[position]=='\t'||source[position]=='\r'||source[position]=='\n'||source[position]=='\f'))++position;
      if(position==source.size())return {TokenKind::End,{}};
      if(source.compare(position,2,"--")==0||source[position]=='#') {
        auto end=source.find('\n',position);position=end==std::string::npos?source.size():end+1;continue;
      }
      if(source.compare(position,2,"/*")==0) {
        auto end=source.find("*/",position+2);if(end==std::string::npos)syntax("unterminated SQL comment");position=end+2;continue;
      }
      break;
    }
    unsigned char c=source[position++];
    if(c=='\''||c=='"'||c=='`') {
      std::string text;char quote=char(c);
      while(position<source.size()) {
        char v=source[position++];
        if(v==quote) {
          if(position<source.size()&&source[position]==quote){++position;text+=quote;continue;}
          return {quote=='\''?TokenKind::String:TokenKind::Identifier,std::move(text)};
        }
        if(v=='\\'&&quote=='\'') {
          if(position==source.size())syntax("unterminated string escape");
          char escape=source[position++];
          switch(escape){case 'n':text+='\n';break;case 'r':text+='\r';break;case 't':text+='\t';break;case 'b':text+='\b';break;case '0':text+='\0';break;case 'Z':text+=char(26);break;default:text+=escape;}
        } else text+=v;
      }
      syntax("unterminated quoted SQL token");
    }
    if((c>='0'&&c<='9')||(c=='.'&&position<source.size()&&source[position]>='0'&&source[position]<='9')) {
      size_t begin=position-1;
      while(position<source.size()&&source[position]>='0'&&source[position]<='9')++position;
      if(c!='.'&&position<source.size()&&source[position]=='.') {
        ++position;while(position<source.size()&&source[position]>='0'&&source[position]<='9')++position;
      }
      if(position<source.size()&&(source[position]=='e'||source[position]=='E')) {
        ++position;if(position<source.size()&&(source[position]=='+'||source[position]=='-'))++position;
        size_t first=position;while(position<source.size()&&source[position]>='0'&&source[position]<='9')++position;
        if(position==first)syntax("invalid numeric exponent");
      }
      return {TokenKind::Number,source.substr(begin,position-begin)};
    }
    if((c>='a'&&c<='z')||(c>='A'&&c<='Z')||c=='_'||c>=128) {
      size_t begin=position-1;
      while(position<source.size()) {
        auto v=static_cast<unsigned char>(source[position]);
        if((v>='a'&&v<='z')||(v>='A'&&v<='Z')||(v>='0'&&v<='9')||v=='_'||v=='$'||v>=128)++position;else break;
      }
      return {TokenKind::Word,lower(source.substr(begin,position-begin))};
    }
    std::string text(1,char(c));
    if((c=='<'||c=='>'||c=='!')&&position<source.size()&&(source[position]=='='||(c=='<'&&source[position]=='>')))text+=source[position++];
    return {TokenKind::Symbol,std::move(text)};
  }
};
bool reserved(const std::string& text) {
  static const std::set<std::string> words={"and","as","asc","begin","between","bigint","by","case","check","commit","constraint","create","default","delete","desc","distinct","drop","end","false","foreign","from","group","having","in","index","insert","into","is","join","key","like","limit","not","null","offset","on","or","order","primary","references","rollback","select","set","table","true","union","unique","update","values","varchar","vector","where","with"};
  return words.count(text)!=0;
}
class Parser {
  Lexer lexer;
  Token token;
  void advance(){token=lexer.next();}
  bool is(const std::string& text)const{return token.kind!=TokenKind::String&&token.kind!=TokenKind::Identifier&&token.text==text;}
  bool eat(const std::string& text){if(!is(text))return false;advance();return true;}
  void expect(const std::string& text){if(!eat(text))syntax("expected '"+text+"', found '"+token.text+"'");}
  std::string identifier() {
    if(token.kind!=TokenKind::Word&&token.kind!=TokenKind::Identifier)syntax("expected identifier");
    if(token.kind==TokenKind::Word&&reserved(token.text))syntax("reserved word must be quoted: "+token.text);
    auto text=token.text;
    if(text.empty()||text.size()>128||text.find('\0')!=std::string::npos)syntax("identifier must contain 1..128 non-NUL bytes");
    advance();return text;
  }
  uint64_t unsigned_integer() {
    if(token.kind!=TokenKind::Number)syntax("expected unsigned integer");
    uint64_t value=0;auto r=std::from_chars(token.text.data(),token.text.data()+token.text.size(),value);
    if(r.ec!=std::errc{}||r.ptr!=token.text.data()+token.text.size())syntax("invalid unsigned integer");
    advance();return value;
  }
  Literal literal() {
    if(token.kind==TokenKind::String){Literal result{token.text,true,false};advance();return result;}
    if(eat("[")) {
      std::string text="[";bool first=true;
      if(!eat("]")) do {
        if(token.kind==TokenKind::String||is("["))syntax("vector element must be numeric");
        auto value=literal();if(value.quoted||value.vector)syntax("vector element must be numeric");
        if(!first)text+=',';
        first=false;text+=value.text;
        if(eat("]"))break;
        expect(",");
      }while(true);
      text+=']';return {text,false,true};
    }
    std::string sign;if(eat("-"))sign="-";else if(eat("+"))sign="+";
    if(token.kind!=TokenKind::Number&&!(token.kind==TokenKind::Word&&(token.text=="nan"||token.text=="inf"||token.text=="infinity")))syntax("expected literal value");
    auto text=sign+token.text;advance();return {text,false,false};
  }
  Expression expression(bool star=false) {
    Expression result;
    if(star&&eat("*")){result.column="*";return result;}
    if(is("l2_distance")) {
      advance();expect("(");result.distance=true;
      if(token.kind==TokenKind::String||is("[")) {result.query=literal();expect(",");result.column=identifier();}
      else {result.column=identifier();expect(",");result.query=literal();}
      expect(")");return result;
    }
    result.column=identifier();return result;
  }
  void where(Statement& statement) {
    if(!eat("where"))return;
    do {
      Condition condition;condition.column=identifier();
      if(!is("=")&&!is("<")&&!is("<=")&&!is(">")&&!is(">="))syntax("unsupported comparison operator");
      condition.op=token.text;advance();condition.value=literal();statement.conditions.push_back(std::move(condition));
    }while(eat("and"));
  }
  Statement create() {
    Statement result{};
    if(eat("vector")) {
      result.kind=Statement::CreateIndex;expect("index");result.index=identifier();expect("on");result.table=identifier();expect("(");
      Column column;column.name=identifier();result.columns.push_back(column);expect(")");return result;
    }
    result.kind=Statement::Create;expect("table");result.table=identifier();expect("(");
    std::optional<std::string> table_key;size_t inline_keys=0,vectors=0;
    do {
      if(eat("primary")) {
        expect("key");expect("(");auto key=identifier();expect(")");
        if(table_key)syntax("multiple primary keys");
        table_key=key;
      } else {
        Column column;column.name=identifier();
        if(eat("bigint"))column.type=Type::Bigint;
        else {
          if(eat("varchar"))column.type=Type::Varchar;
          else if(eat("vector")){column.type=Type::Vector;++vectors;}
          else syntax("unsupported column type");
          expect("(");auto width=unsigned_integer();expect(")");
          if(!width||width>std::numeric_limits<uint32_t>::max())syntax("column width must be a positive uint32");
          column.width=static_cast<uint32_t>(width);
        }
        if(eat("primary")){expect("key");column.primary=true;++inline_keys;}
        if(std::any_of(result.columns.begin(),result.columns.end(),[&](const Column& prior){return prior.name==column.name;}))syntax("duplicate column name");
        result.columns.push_back(std::move(column));
      }
    }while(eat(","));
    expect(")");
    if(result.columns.empty()||vectors>1||inline_keys+table_key.has_value()!=1)syntax("table requires one BIGINT primary key and at most one vector column");
    if(table_key) {
      auto it=std::find_if(result.columns.begin(),result.columns.end(),[&](const Column& c){return c.name==*table_key;});
      if(it==result.columns.end())syntax("unknown primary key column");
      it->primary=true;
    }
    for(auto& column:result.columns)if(column.primary&&column.type!=Type::Bigint)syntax("primary key must be BIGINT");
    return result;
  }
 public:
  explicit Parser(const std::string& sql):lexer(sql){advance();}
  Statement run() {
    Statement result{};
    if(eat("create"))result=create();
    else if(eat("insert")) {
      result.kind=Statement::Insert;expect("into");result.table=identifier();
      if(eat("(")){do{auto column=identifier();if(std::find(result.insert_columns.begin(),result.insert_columns.end(),column)!=result.insert_columns.end())syntax("duplicate INSERT column");result.insert_columns.push_back(column);}while(eat(","));expect(")");}
      expect("values");do{expect("(");std::vector<Literal> row;do{row.push_back(literal());}while(eat(","));expect(")");result.values.push_back(std::move(row));}while(eat(","));
    } else if(eat("select")) {
      result.kind=Statement::Select;
      do {
        auto projection=expression(true);
        if(eat("as"))projection.alias=identifier();
        else if((token.kind==TokenKind::Word&&!reserved(token.text))||token.kind==TokenKind::Identifier)projection.alias=identifier();
        result.projection.push_back(std::move(projection));
      }while(eat(","));
      if(result.projection.size()>1&&std::any_of(result.projection.begin(),result.projection.end(),[](const Expression& e){return e.column=="*";}))syntax("SELECT * must be the sole projection");
      if(result.projection[0].column=="*"&&!result.projection[0].alias.empty())syntax("SELECT * cannot have an alias");
      expect("from");result.table=identifier();where(result);
      if(eat("order")){expect("by");do{Ordering order;order.expression=expression();if(eat("desc"))order.descending=true;else eat("asc");result.ordering.push_back(std::move(order));}while(eat(","));}
      if(eat("limit"))result.limit=unsigned_integer();
    } else if(eat("update")) {
      result.kind=Statement::Update;result.table=identifier();expect("set");
      do {auto column=identifier();expect("=");auto value=literal();if(std::any_of(result.assignments.begin(),result.assignments.end(),[&](const auto& prior){return prior.first==column;}))syntax("duplicate UPDATE assignment");result.assignments.emplace_back(std::move(column),std::move(value));}while(eat(","));where(result);
    } else if(eat("delete")){result.kind=Statement::Delete;expect("from");result.table=identifier();where(result);}
    else if(eat("begin")){result.kind=Statement::Begin;eat("work");}
    else if(eat("start")){result.kind=Statement::Begin;expect("transaction");}
    else if(eat("commit")){result.kind=Statement::Commit;eat("work");}
    else if(eat("rollback")){result.kind=Statement::Rollback;eat("work");}
    else syntax("unsupported SQL statement");
    eat(";");if(token.kind!=TokenKind::End)syntax("unexpected token: "+token.text);
    return result;
  }
};

float component(std::string_view text) {
  if(text.empty())throw Error("invalid_vector","empty vector component");
  if(text.front()=='+')text.remove_prefix(1);
  double number=0;auto result=std::from_chars(text.data(),text.data()+text.size(),number,std::chars_format::general);
  if(result.ec==std::errc::result_out_of_range) {
    // from_chars also reports underflow. SQL permits rounding a finite tiny
    // input to float32 zero, but never permits an overflowing/non-finite input.
    std::string copy(text);char* end=nullptr;long double wide=std::strtold(copy.c_str(),&end);
    if(end==copy.c_str()+copy.size()&&std::isfinite(wide)&&std::fabs(wide)<=std::numeric_limits<float>::max())return static_cast<float>(wide);
    throw Error("invalid_vector","vector component overflows float32");
  }
  if(result.ec!=std::errc{}||result.ptr!=text.data()+text.size()||!std::isfinite(number)||std::fabs(number)>std::numeric_limits<float>::max())throw Error("invalid_vector","vector component must be finite float32");
  return static_cast<float>(number);
}
}

size_t utf8_length(const std::string& value) {
  size_t count=0;
  for(size_t position=0;position<value.size();++count) {
    auto first=static_cast<unsigned char>(value[position++]);
    if(first<0x80)continue;
    unsigned code;size_t following;unsigned minimum;
    if(first>=0xc2&&first<=0xdf){code=first&31;following=1;minimum=0x80;}
    else if(first>=0xe0&&first<=0xef){code=first&15;following=2;minimum=0x800;}
    else if(first>=0xf0&&first<=0xf4){code=first&7;following=3;minimum=0x10000;}
    else throw Error("invalid_utf8","invalid UTF-8 leading byte");
    if(following>value.size()-position)throw Error("invalid_utf8","truncated UTF-8 sequence");
    for(size_t i=0;i<following;++i){auto next=static_cast<unsigned char>(value[position++]);if((next&0xc0)!=0x80)throw Error("invalid_utf8","invalid UTF-8 continuation");code=(code<<6)|(next&63);}
    if(code<minimum||code>0x10ffff||(code>=0xd800&&code<=0xdfff))throw Error("invalid_utf8","invalid UTF-8 code point");
  }
  return count;
}
Statement parse(const std::string& sql) {utf8_length(sql);return Parser(sql).run();}

Value convert(const Literal& literal,const Column& column) {
  if(column.type==Type::Bigint) {
    if(literal.vector)throw Error("type_mismatch","BIGINT requires an integer");
    std::string_view text=literal.text;if(!text.empty()&&text.front()=='+')text.remove_prefix(1);
    int64_t value=0;auto r=std::from_chars(text.data(),text.data()+text.size(),value);
    if(text.empty()||r.ec!=std::errc{}||r.ptr!=text.data()+text.size())throw Error("numeric_error","invalid or overflowing BIGINT");
    return value;
  }
  if(column.type==Type::Varchar) {
    if(!literal.quoted||literal.vector)throw Error("type_mismatch","VARCHAR requires a quoted string");
    if(utf8_length(literal.text)>column.width)throw Error("string_too_long","VARCHAR character limit exceeded");
    return literal.text;
  }
  if(!column.width)throw Error("dimension_mismatch","vector dimension must be positive");
  std::string_view text=literal.text;size_t position=0;
  auto space=[&]{while(position<text.size()&&(text[position]==' '||text[position]=='\t'||text[position]=='\r'||text[position]=='\n'))++position;};
  space();if(position==text.size()||text[position++]!='[')throw Error("invalid_vector","vector must be an array");
  Vector vector;vector.reserve(std::min<size_t>(column.width,1024));space();
  if(position<text.size()&&text[position]==']')++position;
  else for(;;) {
    space();size_t begin=position;
    while(position<text.size()&&text[position]!=','&&text[position]!=']'&&text[position]!=' '&&text[position]!='\t'&&text[position]!='\r'&&text[position]!='\n')++position;
    if(vector.size()>=column.width)throw Error("dimension_mismatch","vector dimension mismatch");
    vector.push_back(component(text.substr(begin,position-begin)));space();
    if(position==text.size())throw Error("invalid_vector","unterminated vector");
    if(text[position++]==']')break;
    if(text[position-1]!=',')throw Error("invalid_vector","expected vector separator");
  }
  space();if(position!=text.size())throw Error("invalid_vector","unexpected vector suffix");
  if(vector.size()!=column.width)throw Error("dimension_mismatch","vector dimension mismatch");
  return vector;
}
}
