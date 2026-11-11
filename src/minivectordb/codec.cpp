#include "types.hpp"
#include <bit>
#include <cmath>
#include <limits>
#include <type_traits>

namespace mvdb {
namespace {
template<class U>void integer(std::string& out,U value) {
  static_assert(std::is_unsigned_v<U>);
  for(size_t i=0;i<sizeof(U);++i){out+=static_cast<char>(value&255);value>>=8;}
}
void bytes(std::string& out,const std::string& value) {
  if(value.size()>std::numeric_limits<uint32_t>::max())throw Error("value_too_large","encoded string exceeds uint32");
  integer(out,static_cast<uint32_t>(value.size()));out+=value;
}
class Reader {
  const std::string& data;
  size_t position=0;
 public:
  explicit Reader(const std::string& source):data(source){}
  size_t remaining()const{return data.size()-position;}
  template<class U>U integer() {
    static_assert(std::is_unsigned_v<U>);if(sizeof(U)>remaining())throw Error("corrupt_data","truncated integer");
    uint64_t value=0;for(size_t i=0;i<sizeof(U);++i)value|=uint64_t(static_cast<unsigned char>(data[position++]))<<(8*i);return static_cast<U>(value);
  }
  std::string bytes() {
    auto n=integer<uint32_t>();if(n>remaining())throw Error("corrupt_data","truncated string");
    auto value=data.substr(position,n);position+=n;return value;
  }
  void finish()const{if(remaining())throw Error("corrupt_data","unexpected encoded suffix");}
};
}
std::string encode_schema(const Schema& schema) {
  std::string out="MVS1";bytes(out,schema.name);
  if(schema.columns.empty()||schema.columns.size()>std::numeric_limits<uint32_t>::max())throw Error("invalid_schema","invalid column count");
  integer(out,static_cast<uint32_t>(schema.columns.size()));
  for(const auto& column:schema.columns){bytes(out,column.name);integer(out,static_cast<uint8_t>(column.type));integer(out,column.width);integer(out,uint8_t(column.primary));}
  bytes(out,schema.vector_index);return out;
}
Schema decode_schema(const std::string& data) {
  if(data.substr(0,4)!="MVS1")throw Error("corrupt_data","invalid schema version");
  auto body=data.substr(4);Reader reader(body);Schema schema;schema.name=reader.bytes();auto count=reader.integer<uint32_t>();
  if(!count||count>reader.remaining()/10)throw Error("corrupt_data","invalid schema column count");
  unsigned primary_count=0,vector_count=0;
  for(uint32_t i=0;i<count;++i){Column column;column.name=reader.bytes();auto type=reader.integer<uint8_t>();if(type>uint8_t(Type::Vector))throw Error("corrupt_data","invalid column type");column.type=static_cast<Type>(type);column.width=reader.integer<uint32_t>();auto primary=reader.integer<uint8_t>();if(primary>1)throw Error("corrupt_data","invalid primary flag");column.primary=primary;
    if(column.primary){if(column.type!=Type::Bigint)throw Error("corrupt_data","invalid primary type");schema.primary=i;++primary_count;}
    if(column.type==Type::Vector){schema.vector_column=static_cast<int>(i);++vector_count;}
    if(column.type!=Type::Bigint&&!column.width)throw Error("corrupt_data","zero width column");
    schema.columns.push_back(std::move(column));
  }
  if(primary_count!=1||vector_count>1)throw Error("corrupt_data","invalid schema keys");
  schema.vector_index=reader.bytes();reader.finish();return schema;
}
std::string encode_row(const Row& row) {
  if(row.size()>std::numeric_limits<uint32_t>::max())throw Error("value_too_large","too many row columns");
  std::string out;integer(out,static_cast<uint32_t>(row.size()));
  for(const auto& value:row) {
    integer(out,static_cast<uint8_t>(value.index()));
    if(auto p=std::get_if<int64_t>(&value))integer(out,std::bit_cast<uint64_t>(*p));
    else if(auto p=std::get_if<std::string>(&value))bytes(out,*p);
    else if(auto p=std::get_if<Vector>(&value)) {
      if(p->size()>std::numeric_limits<uint32_t>::max())throw Error("value_too_large","vector too large");
      integer(out,static_cast<uint32_t>(p->size()));for(float component:*p){if(!std::isfinite(component))throw Error("invalid_vector","non-finite stored vector");integer(out,std::bit_cast<uint32_t>(component));}
    } else {auto real=std::get<double>(value);if(!std::isfinite(real))throw Error("numeric_error","non-finite stored number");integer(out,std::bit_cast<uint64_t>(real));}
  }
  return out;
}
Row decode_row(const std::string& data) {
  Reader reader(data);auto count=reader.integer<uint32_t>();if(count>reader.remaining())throw Error("corrupt_data","invalid row column count");Row row;row.reserve(count);
  for(uint32_t i=0;i<count;++i) {
    auto type=reader.integer<uint8_t>();
    if(type==0)row.emplace_back(std::bit_cast<int64_t>(reader.integer<uint64_t>()));
    else if(type==1)row.emplace_back(reader.bytes());
    else if(type==2){auto dimension=reader.integer<uint32_t>();if(dimension>reader.remaining()/4)throw Error("corrupt_data","truncated vector");Vector vector;vector.reserve(dimension);for(uint32_t j=0;j<dimension;++j){auto value=std::bit_cast<float>(reader.integer<uint32_t>());if(!std::isfinite(value))throw Error("corrupt_data","non-finite stored vector");vector.push_back(value);}row.emplace_back(std::move(vector));}
    else if(type==3){auto value=std::bit_cast<double>(reader.integer<uint64_t>());if(!std::isfinite(value))throw Error("corrupt_data","non-finite stored number");row.emplace_back(value);}
    else throw Error("corrupt_data","invalid stored value tag");
  }
  reader.finish();return row;
}
std::string table_prefix(const std::string& table){return "r/"+std::to_string(table.size())+":"+table+"/";}
std::string row_key(const std::string& table,int64_t primary) {
  std::string result=table_prefix(table);uint64_t ordered=std::bit_cast<uint64_t>(primary)^(uint64_t(1)<<63);
  for(int byte=7;byte>=0;--byte)result+=static_cast<char>((ordered>>(8*byte))&255);
  return result;
}
}
