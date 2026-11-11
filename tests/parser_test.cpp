#include "minivectordb/types.hpp"
#include <cassert>
#include <cmath>
#include <iostream>
#include <limits>

using namespace mvdb;
template<class F> void rejected(F function) {bool thrown=false;try{function();}catch(const Error& e){thrown=!e.code.empty();}assert(thrown);}
int main() {
  auto schema_statement=parse("/* before */ CREATE TABLE Docs(id BIGINT, text VARCHAR(4), v VECTOR(2), PRIMARY KEY(id)); --after");
  assert(schema_statement.table=="docs"&&schema_statement.columns.size()==3&&schema_statement.columns[0].primary);
  auto insert=parse("INSERT INTO docs(text,id,v) VALUES ('a;''b',-9223372036854775808,'[16777217,0]'),('🙂',2,[0,+1.5e-2]);");
  assert(insert.values[0][0].text=="a;'b"&&insert.values[1][2].vector);
  auto select=parse("SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM docs WHERE id>=-3 AND text='🙂' ORDER BY d DESC,id ASC LIMIT 20;");
  assert(select.conditions.size()==2&&select.ordering.size()==2&&select.ordering[0].descending&&select.limit==20);
  auto index=parse("CREATE VECTOR INDEX vi ON docs(v);");assert(index.columns[0].name=="v");
  Column bigint{"id",Type::Bigint,0,true},string{"s",Type::Varchar,2,false},vector{"v",Type::Vector,2,false};
  assert(std::get<int64_t>(convert({"-9223372036854775808"},bigint))==std::numeric_limits<int64_t>::min());
  assert(std::get<int64_t>(convert({"9223372036854775807"},bigint))==std::numeric_limits<int64_t>::max());
  rejected([&]{convert({"9223372036854775808"},bigint);});
  rejected([&]{convert({"-9223372036854775809"},bigint);});
  rejected([&]{convert({"1.0"},bigint);});
  assert(utf8_length("你🙂")==2);
  assert(std::get<std::string>(convert({"你🙂",true},string))=="你🙂");
  rejected([&]{convert({"你🙂a",true},string);});
  for(auto invalid:{std::string("\xc0\x80",2),std::string("\xed\xa0\x80",3),std::string("\xf4\x90\x80\x80",4),std::string("\xe4\xb8",2)})rejected([&]{utf8_length(invalid);});
  assert(std::get<Vector>(convert({"[16777217,0]",true},vector))[0]==16777216.0f);
  assert(std::get<Vector>(convert({"[1e-5000,0]",true},vector))[0]==0.0f);
  assert(std::isfinite(std::get<Vector>(convert({"[3.4028234663852886e38,0]",true},vector))[0]));
  for(auto invalid:{"[NaN,0]","[Infinity,0]","[-inf,0]","[3.5e38,0]","[1e9999,0]","[1]","[1,2,3]","[1,]","[1,2]x","[]","[1 2,0]","[1,,0]"})rejected([&]{convert({invalid,true},vector);});
  for(auto invalid:{"CREATE TABLE t(id BIGINT);","CREATE TABLE t(id BIGINT PRIMARY KEY,x VECTOR(0));","CREATE TABLE t(id VARCHAR(2) PRIMARY KEY);","CREATE TABLE t(id BIGINT PRIMARY KEY,x VECTOR(2),y VECTOR(2));","CREATE TABLE t(id BIGINT PRIMARY KEY,id BIGINT);","CREATE TABLE t(id BIGINT PRIMARY KEY,PRIMARY KEY(id));","SELECT COUNT(*) FROM docs;","SELECT id FROM docs WHERE id=1 OR id=2;","SELECT id FROM docs LIMIT -1;","SELECT id FROM docs LIMIT 1.5;","SELECT id FROM docs; DELETE FROM docs;","SELECT id FROM docs WHERE id!=1;","INSERT INTO docs(id,id) VALUES(1,2);","UPDATE docs SET text='a',text='b';","ALTER TABLE docs ADD x BIGINT;"})rejected([&]{parse(invalid);});
  Schema schema{"docs",schema_statement.columns,0,2,"vi"};
  auto encoded=encode_schema(schema);auto decoded=decode_schema(encoded);
  assert(decoded.name==schema.name&&decoded.primary==0&&decoded.vector_column==2&&decoded.vector_index=="vi");
  Row row{std::numeric_limits<int64_t>::min(),std::string("a\0你🙂",9),Vector{16777216.0f,-0.0f},3.14};
  auto bytes=encode_row(row);assert(decode_row(bytes)==row);
  for(size_t size=0;size<bytes.size();++size)rejected([&]{decode_row(bytes.substr(0,size));});
  rejected([&]{decode_row(bytes+"x");});rejected([&]{decode_schema(encoded.substr(0,encoded.size()-1));});
  assert(row_key("docs",std::numeric_limits<int64_t>::min())<row_key("docs",-1));
  assert(row_key("docs",-1)<row_key("docs",0)&&row_key("docs",0)<row_key("docs",std::numeric_limits<int64_t>::max()));
  assert(table_prefix("x/")!=table_prefix("x"));
  std::cout<<"PASS parser/type/codec boundaries\n";
}
