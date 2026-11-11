#include "engine.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <queue>
#include <set>
#include <string_view>
#include <unistd.h>

namespace mvdb {
namespace {
size_t column_index(const Schema& schema, const std::string& name) {
  for (size_t i=0;i<schema.columns.size();++i) if(schema.columns[i].name==name) return i;
  throw Error("unknown_column", "unknown column: "+name);
}
Schema schema_for(Storage& storage,const std::string& name) {
  auto bytes=storage.get("s/"+name);
  if(!bytes) throw Error("unknown_table","unknown table: "+name);
  return decode_schema(*bytes);
}
int compare(const Value& a,const Value& b) {
  if(a.index()!=b.index()) throw Error("type_mismatch","incompatible values in comparison");
  if(auto x=std::get_if<int64_t>(&a)) {auto y=std::get<int64_t>(b);return *x<y?-1:*x>y?1:0;}
  if(auto x=std::get_if<std::string>(&a)) {auto& y=std::get<std::string>(b);return *x<y?-1:*x>y?1:0;}
  if(auto x=std::get_if<double>(&a)) {auto y=std::get<double>(b);return *x<y?-1:*x>y?1:0;}
  throw Error("type_mismatch","vector ordering and comparisons are unsupported");
}
struct Predicate {size_t column;std::string op;Value value;};
std::vector<Predicate> bind_conditions(const Schema& schema,const std::vector<Condition>& conditions) {
  std::vector<Predicate> result;
  for(auto& condition:conditions) {
    size_t i=column_index(schema,condition.column);
    if(schema.columns[i].type==Type::Vector) throw Error("type_mismatch","WHERE requires an ordinary column");
    if(condition.op!="="&&condition.op!="<"&&condition.op!="<="&&condition.op!=">"&&condition.op!=">=") throw Error("unsupported_sql","unsupported comparison");
    auto comparison_column=schema.columns[i];
    // A VARCHAR's storage width constrains writes, not comparison literals.
    if(comparison_column.type==Type::Varchar)comparison_column.width=std::numeric_limits<uint32_t>::max();
    result.push_back({i,condition.op,convert(condition.value,comparison_column)});
  }
  return result;
}
bool matches(const Row& row,const std::vector<Predicate>& predicates) {
  for(auto& p:predicates) {
    if(p.column>=row.size()) throw Error("corrupt_data","row does not match schema");
    int c=compare(row[p.column],p.value);
    bool yes=p.op=="="?c==0:p.op=="<"?c<0:p.op=="<="?c<=0:p.op==">"?c>0:c>=0;
    if(!yes) return false;
  }
  return true;
}
struct BoundExpression {size_t column;bool distance;Vector query;std::string name;};
BoundExpression bind_expression(const Schema& schema,const Expression& expression) {
  size_t i=column_index(schema,expression.column);
  BoundExpression bound{i,expression.distance,{},expression.alias.empty()?expression.column:expression.alias};
  if(expression.distance) {
    if(schema.columns[i].type!=Type::Vector) throw Error("type_mismatch","L2_DISTANCE requires a vector column");
    bound.query=std::get<Vector>(convert(expression.query,schema.columns[i]));
    if(expression.alias.empty()) bound.name="L2_DISTANCE("+expression.column+", '"+expression.query.text+"')";
  }
  return bound;
}
Value evaluate(const BoundExpression& expression,const Row& row) {
  if(expression.column>=row.size()) throw Error("corrupt_data","row does not match schema");
  if(!expression.distance) return row[expression.column];
  const auto& stored=std::get<Vector>(row[expression.column]);
  if(stored.size()!=expression.query.size()) throw Error("corrupt_data","stored vector dimension mismatch");
  double squared=0;
  for(size_t i=0;i<stored.size();++i) {double d=double(stored[i])-double(expression.query[i]);squared+=d*d;}
  return std::sqrt(squared);
}
struct BoundOrdering {BoundExpression expression;bool descending;};
struct Entry {Row keys;int64_t primary;Row projected;};
struct Better {
  std::vector<bool> descending;
  bool operator()(const Entry& a,const Entry& b) const {
    for(size_t i=0;i<descending.size();++i) {int c=compare(a.keys[i],b.keys[i]);if(c) return descending[i]?c>0:c<0;}
    return a.primary<b.primary;
  }
};
size_t value_bytes(const Value& value) {
  size_t bytes=sizeof(Value);
  if(auto p=std::get_if<std::string>(&value)) bytes+=p->size();
  if(auto p=std::get_if<Vector>(&value)) bytes+=p->size()*sizeof(float);
  return bytes;
}
size_t entry_bytes(const Entry& entry) {
  size_t bytes=sizeof(Entry)+64;
  for(auto& value:entry.keys) bytes+=value_bytes(value);
  for(auto& value:entry.projected) bytes+=value_bytes(value);
  return bytes;
}
class Temporary {
  FILE* file=nullptr;
public:
  explicit Temporary(const std::filesystem::path& directory) {
    auto name=(directory/"query-XXXXXX").string();std::vector<char> path(name.begin(),name.end());path.push_back(0);
    int fd=::mkstemp(path.data());if(fd<0) throw Error("io_error","cannot create query temporary file");
    ::unlink(path.data());file=::fdopen(fd,"w+b");if(!file){::close(fd);throw Error("io_error","cannot open query temporary file");}
  }
  ~Temporary(){if(file)std::fclose(file);}
  void write(const std::string& bytes) {
    if(bytes.size()>std::numeric_limits<uint32_t>::max()) throw Error("result_too_large","row exceeds supported length");
    uint32_t n=static_cast<uint32_t>(bytes.size());
    if(std::fwrite(&n,sizeof(n),1,file)!=1||std::fwrite(bytes.data(),1,n,file)!=n) throw Error("io_error","temporary file write failed");
  }
  void rewind() {if(std::fflush(file)||::fseek(file,0,SEEK_SET)) throw Error("io_error","temporary file seek failed");}
  std::optional<std::string> read() {
    uint32_t n;size_t got=std::fread(&n,1,sizeof(n),file);
    if(!got&&!std::ferror(file)) return std::nullopt;
    if(got!=sizeof(n)||n>128*1024*1024) throw Error("io_error","invalid temporary record");
    std::string bytes(n,'\0');if(std::fread(bytes.data(),1,n,file)!=n) throw Error("io_error","temporary file read failed");return bytes;
  }
};
std::string encode_entry(const Entry& entry) {
  Row row=entry.keys;row.emplace_back(entry.primary);row.insert(row.end(),entry.projected.begin(),entry.projected.end());return encode_row(row);
}
Entry decode_entry(const std::string& bytes,size_t keys) {
  auto row=decode_row(bytes);if(row.size()<keys+1||!std::holds_alternative<int64_t>(row[keys])) throw Error("io_error","invalid sorted record");
  Entry result;result.keys.assign(std::make_move_iterator(row.begin()),std::make_move_iterator(row.begin()+keys));result.primary=std::get<int64_t>(row[keys]);
  result.projected.assign(std::make_move_iterator(row.begin()+keys+1),std::make_move_iterator(row.end()));return result;
}
class Sorter {
  static constexpr size_t budget=512*1024,fan_in=8;
  std::filesystem::path directory;
  Better better;
  std::optional<uint64_t> limit;
  std::vector<Entry> entries;
  size_t used=0;
  bool heap_mode;
  std::vector<std::vector<std::shared_ptr<Temporary>>> levels;
  std::shared_ptr<Temporary> merge(std::vector<std::shared_ptr<Temporary>> runs) {
    struct Head {Entry entry;size_t run;};
    auto after=[&](const Head& a,const Head& b){return better(b.entry,a.entry);};
    std::priority_queue<Head,std::vector<Head>,decltype(after)> queue(after);
    for(size_t i=0;i<runs.size();++i){runs[i]->rewind();if(auto bytes=runs[i]->read()) queue.push({decode_entry(*bytes,better.descending.size()),i});}
    auto output=std::make_shared<Temporary>(directory);
    while(!queue.empty()) {auto head=queue.top();queue.pop();output->write(encode_entry(head.entry));if(auto bytes=runs[head.run]->read()) queue.push({decode_entry(*bytes,better.descending.size()),head.run});}
    return output;
  }
  void add_run(std::shared_ptr<Temporary> run,size_t level=0) {
    if(levels.size()<=level) levels.resize(level+1);
    levels[level].push_back(std::move(run));
    if(levels[level].size()==fan_in) {auto group=std::move(levels[level]);levels[level].clear();add_run(merge(std::move(group)),level+1);}
  }
  void flush() {
    if(entries.empty()) return;
    std::sort(entries.begin(),entries.end(),better);auto run=std::make_shared<Temporary>(directory);
    for(auto& entry:entries) run->write(encode_entry(entry));
    entries.clear();entries.shrink_to_fit();used=0;add_run(std::move(run));
  }
public:
  Sorter(std::filesystem::path directory_,Better better_,std::optional<uint64_t> limit_):directory(std::move(directory_)),better(std::move(better_)),limit(limit_),heap_mode(limit&&*limit<=4096) {}
  bool rejects(const Entry& entry) const {return heap_mode&&limit&&entries.size()==*limit&&!entries.empty()&&!better(entry,entries.front());}
  void add(Entry entry) {
    size_t bytes=entry_bytes(entry);
    if(heap_mode) {
      if(limit&&*limit==0)return;
      if(rejects(entry))return;
      if(limit&&entries.size()==*limit) {std::pop_heap(entries.begin(),entries.end(),better);used-=entry_bytes(entries.back());entries.pop_back();}
      entries.push_back(std::move(entry));used+=bytes;std::push_heap(entries.begin(),entries.end(),better);
      if(used>budget){heap_mode=false;flush();}
    } else {
      if(!entries.empty()&&used+bytes>budget)flush();
      entries.push_back(std::move(entry));used+=bytes;if(used>budget)flush();
    }
  }
  void each(const std::function<void(const Row&)>& callback) {
    bool disk=false;for(auto& level:levels)if(!level.empty())disk=true;
    if(!disk) {
      std::sort(entries.begin(),entries.end(),better);uint64_t count=0;
      for(auto& entry:entries){if(limit&&count>=*limit)break;callback(entry.projected);++count;}return;
    }
    flush();std::vector<std::shared_ptr<Temporary>> runs;
    for(auto& level:levels)for(auto& run:level)runs.push_back(std::move(run));
    while(runs.size()>1){std::vector<std::shared_ptr<Temporary>> next;for(size_t i=0;i<runs.size();i+=fan_in){auto end=std::min(runs.size(),i+fan_in);std::vector<std::shared_ptr<Temporary>> group(runs.begin()+i,runs.begin()+end);next.push_back(group.size()==1?group.front():merge(std::move(group)));}runs=std::move(next);}
    if(runs.empty())return;
    runs.front()->rewind();uint64_t count=0;
    while((!limit||count<*limit)){auto bytes=runs.front()->read();if(!bytes)break;callback(decode_entry(*bytes,better.descending.size()).projected);++count;}
  }
};
struct Finished {};
void scan_rows(Storage& storage,const Schema& schema,const std::vector<Predicate>& predicates,const std::function<void(const Row&)>& callback) {
  std::optional<int64_t> key;
  for(auto& p:predicates)if(p.column==schema.primary&&p.op=="=") {
    auto value=std::get<int64_t>(p.value);if(key&&*key!=value)return;key=value;
  }
  auto visit=[&](const std::string& bytes){auto row=decode_row(bytes);if(row.size()!=schema.columns.size())throw Error("corrupt_data","row does not match schema");if(matches(row,predicates))callback(row);};
  if(key) {if(auto bytes=storage.get(row_key(schema.name,*key)))visit(*bytes);}
  else storage.scan(table_prefix(schema.name),[&](const std::string&,const std::string& bytes){visit(bytes);});
}
void write_index(Storage& storage,const Schema& schema,const Row& row) {
  if(!schema.vector_index.empty())storage.put("v/"+row_key(schema.name,std::get<int64_t>(row[schema.primary])),encode_row({row[schema.primary],row[size_t(schema.vector_column)]}));
}
uint64_t schema_fingerprint(const Schema& schema) {
  uint64_t hash=1469598103934665603ULL;
  for(unsigned char byte:encode_schema(schema)){hash^=byte;hash*=1099511628211ULL;}
  return hash?hash:1;
}
struct CacheRejected {};
}

// The cache never holds payloads larger than this bound. The remaining 4 KiB
// of the 8 MiB allowance covers the fixed negative-cache metadata in Engine.
struct Engine::ReadCache {
  static constexpr size_t budget=8*1024*1024-4096;
  struct Scalar {
    bool supported=true;
    std::vector<int64_t> integers;
    std::vector<uint16_t> codes;
    std::vector<std::string> dictionary;
  };
  uint64_t fingerprint;
  std::string table;
  size_t dimensions,primary;
  std::vector<int64_t> keys;
  std::vector<float> vectors;
  std::vector<Scalar> scalars;

  // Capacity-based accounting includes all owned buffers, string capacities
  // (conservatively including SSO), and allocator/alignment headroom.
  size_t bytes() const {
    size_t n=sizeof(*this)+table.capacity()+33+keys.capacity()*sizeof(int64_t)+vectors.capacity()*sizeof(float)+scalars.capacity()*sizeof(Scalar)+96;
    for(auto& scalar:scalars){
      n+=scalar.integers.capacity()*sizeof(int64_t)+scalar.codes.capacity()*sizeof(uint16_t)+scalar.dictionary.capacity()*sizeof(std::string)+96;
      for(auto& text:scalar.dictionary)n+=text.capacity()+33;
    }
    return n;
  }
  template<class T>void reserve(std::vector<T>& values,size_t count) {
    if(count>(budget-32)/sizeof(T))throw CacheRejected{};
    size_t additional=count*sizeof(T)+32;
    if(bytes()>budget-additional)throw CacheRejected{};
    values.reserve(count);
    if(bytes()>budget)throw CacheRejected{};
  }
  ReadCache(Storage& storage,const Schema& schema,uint64_t fingerprint_):fingerprint(fingerprint_),table(schema.name),dimensions(schema.columns[size_t(schema.vector_column)].width),primary(schema.primary) {
    if(schema.columns.size()>budget/sizeof(Scalar))throw CacheRejected{};
    size_t count=0,per_row=sizeof(int64_t)+dimensions*sizeof(float);
    for(size_t i=0;i<schema.columns.size();++i)if(i!=primary){
      if(schema.columns[i].type==Type::Bigint)per_row+=sizeof(int64_t);
      else if(schema.columns[i].type==Type::Varchar)per_row+=sizeof(uint16_t);
    }
    if(!per_row||per_row>budget)throw CacheRejected{};
    // Count before allocating: exact reserves avoid geometric vector growth
    // and its transient old+new allocation peak. Stop early on large tables.
    storage.scan(table_prefix(schema.name),[&](const std::string&,const std::string&){if(++count>budget/per_row)throw CacheRejected{};});
    reserve(scalars,schema.columns.size());scalars.resize(schema.columns.size());
    reserve(keys,count);reserve(vectors,count*dimensions);
    for(size_t i=0;i<schema.columns.size();++i)if(i!=primary){
      if(schema.columns[i].type==Type::Bigint)reserve(scalars[i].integers,count);
      else if(schema.columns[i].type==Type::Varchar){reserve(scalars[i].codes,count);reserve(scalars[i].dictionary,256);}
    }
    storage.scan(table_prefix(schema.name),[&](const std::string&,const std::string& encoded){
      auto row=decode_row(encoded);if(row.size()!=schema.columns.size())throw Error("corrupt_data","row does not match schema");
      keys.push_back(std::get<int64_t>(row[primary]));
      const auto& vector=std::get<Vector>(row[size_t(schema.vector_column)]);
      if(vector.size()!=dimensions)throw Error("corrupt_data","stored vector dimension mismatch");
      vectors.insert(vectors.end(),vector.begin(),vector.end());
      for(size_t i=0;i<schema.columns.size();++i)if(i!=primary){
        auto& scalar=scalars[i];
        if(schema.columns[i].type==Type::Bigint)scalar.integers.push_back(std::get<int64_t>(row[i]));
        else if(schema.columns[i].type==Type::Varchar&&scalar.supported){
          const auto& text=std::get<std::string>(row[i]);auto it=std::find(scalar.dictionary.begin(),scalar.dictionary.end(),text);
          if(it==scalar.dictionary.end()){
            if(scalar.dictionary.size()==256||text.size()>budget-33||bytes()>budget-text.size()-33){
              // Keep vector acceleration useful even when an unrelated text
              // column has high cardinality. Filters on this column fall back.
              scalar.supported=false;std::vector<uint16_t>{}.swap(scalar.codes);std::vector<std::string>{}.swap(scalar.dictionary);continue;
            }
            scalar.dictionary.push_back(text);it=scalar.dictionary.end()-1;
            if(bytes()>budget)throw CacheRejected{};
          }
          scalar.codes.push_back(static_cast<uint16_t>(it-scalar.dictionary.begin()));
        }
      }
    });
    if(keys.size()!=count||bytes()>budget)throw CacheRejected{};
  }
  bool supports(const Schema& schema,const std::vector<Predicate>& predicates) const {
    for(auto& p:predicates)if(schema.columns[p.column].type==Type::Varchar&&!scalars[p.column].supported)return false;
    return true;
  }
  struct Neighbor {int64_t primary;double distance;};
  std::vector<Neighbor> nearest(const Schema& schema,const std::vector<Predicate>& predicates,const Vector& query,size_t limit,bool descending,bool primary_descending) const {
    struct Filter {size_t column;std::string op;int64_t integer=0;std::vector<uint8_t> allowed;};
    std::vector<Filter> filters;
    for(auto& predicate:predicates){
      Filter filter{predicate.column,predicate.op,0,{}};
      if(schema.columns[predicate.column].type==Type::Bigint)filter.integer=std::get<int64_t>(predicate.value);
      else{
        for(auto& text:scalars[predicate.column].dictionary){int c=text.compare(std::get<std::string>(predicate.value));filter.allowed.push_back(predicate.op=="="?c==0:predicate.op=="<"?c<0:predicate.op=="<="?c<=0:predicate.op==">"?c>0:c>=0);}
      }
      filters.push_back(std::move(filter));
    }
    auto better=[&](const Neighbor& a,const Neighbor& b){if(a.distance!=b.distance)return descending?a.distance>b.distance:a.distance<b.distance;return primary_descending?a.primary>b.primary:a.primary<b.primary;};
    std::vector<Neighbor> heap;heap.reserve(limit);
    for(size_t i=0;i<keys.size();++i){
      bool yes=true;
      for(auto& filter:filters){
        if(schema.columns[filter.column].type==Type::Varchar){if(!filter.allowed[scalars[filter.column].codes[i]]){yes=false;break;}}
        else{int64_t value=filter.column==primary?keys[i]:scalars[filter.column].integers[i];int c=value<filter.integer?-1:value>filter.integer?1:0;bool match=filter.op=="="?c==0:filter.op=="<"?c<0:filter.op=="<="?c<=0:filter.op==">"?c>0:c>=0;if(!match){yes=false;break;}}
      }
      if(!yes)continue;
      const float* stored=vectors.data()+i*dimensions;double squared=0;
      for(size_t j=0;j<dimensions;++j){double delta=double(stored[j])-double(query[j]);squared+=delta*delta;}
      Neighbor neighbor{keys[i],std::sqrt(squared)};
      if(heap.size()<limit){heap.push_back(neighbor);std::push_heap(heap.begin(),heap.end(),better);}
      else if(better(neighbor,heap.front())){std::pop_heap(heap.begin(),heap.end(),better);heap.back()=neighbor;std::push_heap(heap.begin(),heap.end(),better);}
    }
    std::sort(heap.begin(),heap.end(),better);return heap;
  }
};

Engine::Engine(const std::filesystem::path& directory,size_t cache_bytes):storage(directory,cache_bytes) {
  if(const char* setting=std::getenv("MVDB_DISABLE_SEARCH_CACHE"))search_cache_enabled=std::string_view(setting)!="1";
  if(const char* setting=std::getenv("MVDB_CACHE_TRACE"))cache_trace=std::string_view(setting)=="1";
}
Engine::~Engine()=default;
void Engine::invalidate_cache(){read_cache.reset();rejected_schemas.fill(0);rejected_count=0;reject_all_caching=false;}
void Engine::close(){invalidate_cache();storage.close();}
Result Engine::execute(const std::string& sql,const std::string& search_mode) {
  try {
  if(search_mode!="exact"&&search_mode!="ann")throw Error("invalid_request","invalid search mode");
  auto statement=parse(sql);
  if(statement.kind!=Statement::Select)invalidate_cache();
  if(statement.kind==Statement::Begin){storage.begin();return {};}
  if(statement.kind==Statement::Commit){if(storage.in_transaction())storage.commit();return {};}
  if(statement.kind==Statement::Rollback){if(storage.in_transaction())storage.rollback();return {};}
  if(statement.kind==Statement::Select){
    auto result=execute_statement(statement,search_mode);auto each=std::move(result.each);
    result.each=[this,each=std::move(each)](const auto& callback){try{each(callback);}catch(...){invalidate_cache();throw;}};
    return result;
  }
  bool automatic=!storage.in_transaction();if(automatic)storage.begin();auto point=storage.savepoint();
  try{auto result=execute_statement(statement,search_mode);if(automatic)storage.commit();return result;}
  catch(...){storage.rollback_to(point);if(automatic)storage.rollback();throw;}
  }catch(...){invalidate_cache();throw;}
}
Result Engine::execute_statement(const Statement& statement,const std::string&) {
  Result result;
  if(statement.kind==Statement::Create) {
    if(storage.get("s/"+statement.table))throw Error("table_exists","table already exists");
    if(statement.columns.empty())throw Error("invalid_schema","table must have columns");
    Schema schema;schema.name=statement.table;schema.columns=statement.columns;size_t primary_count=0;std::set<std::string> names;
    for(size_t i=0;i<schema.columns.size();++i){auto& column=schema.columns[i];
      if(!names.insert(column.name).second)throw Error("invalid_schema","duplicate column name");
      if(column.primary){++primary_count;schema.primary=i;if(column.type!=Type::Bigint)throw Error("invalid_schema","primary key must be BIGINT");}
      if(column.type!=Type::Bigint&&column.width==0)throw Error("invalid_schema","column width must be positive");
      if(column.type==Type::Vector){if(schema.vector_column>=0)throw Error("invalid_schema","at most one vector column is supported");schema.vector_column=int(i);}
    }
    if(primary_count!=1)throw Error("invalid_schema","exactly one primary key is required");
    storage.put("s/"+schema.name,encode_schema(schema));return result;
  }
  auto schema=schema_for(storage,statement.table);
  if(statement.kind==Statement::CreateIndex) {
    if(statement.columns.size()!=1)throw Error("invalid_schema","vector index requires one column");
    auto column=column_index(schema,statement.columns.front().name);
    if(schema.columns[column].type!=Type::Vector)throw Error("type_mismatch","index column must be VECTOR");
    if(!schema.vector_index.empty())throw Error("index_exists","table already has a vector index");
    storage.scan("s/",[&](const std::string&,const std::string& bytes){if(decode_schema(bytes).vector_index==statement.index)throw Error("index_exists","index already exists");});
    // Separate the scan from index insertion, so B+tree splits never invalidate
    // an active iterator. Temporary rows stay on disk even for very large tables.
    auto rows=std::make_shared<Temporary>(storage.directory());
    storage.scan(table_prefix(schema.name),[&](const std::string&,const std::string& bytes){auto row=decode_row(bytes);rows->write(encode_row({row[schema.primary],row[column]}));});
    rows->rewind();while(auto bytes=rows->read()){auto row=decode_row(*bytes);storage.put("v/"+row_key(schema.name,std::get<int64_t>(row[0])),*bytes);}
    schema.vector_index=statement.index;storage.put("s/"+schema.name,encode_schema(schema));return result;
  }
  if(statement.kind==Statement::Insert) {
    std::vector<size_t> columns;std::set<size_t> seen;
    if(statement.insert_columns.empty()){for(size_t i=0;i<schema.columns.size();++i)columns.push_back(i);}
    else for(auto& name:statement.insert_columns){auto i=column_index(schema,name);if(!seen.insert(i).second)throw Error("invalid_insert","duplicate insert column");columns.push_back(i);}
    if(columns.size()!=schema.columns.size())throw Error("invalid_insert","every column requires a value");
    for(auto& values:statement.values) {
      if(values.size()!=columns.size())throw Error("invalid_insert","insert value count differs from schema");
      Row row(schema.columns.size());for(size_t i=0;i<values.size();++i)row[columns[i]]=convert(values[i],schema.columns[columns[i]]);
      auto key=row_key(schema.name,std::get<int64_t>(row[schema.primary]));if(storage.get(key))throw Error("duplicate_key","duplicate primary key");
      storage.put(key,encode_row(row));write_index(storage,schema,row);++result.affected_rows;
    }
    return result;
  }
  auto predicates=bind_conditions(schema,statement.conditions);
  if(statement.kind==Statement::Update||statement.kind==Statement::Delete) {
    std::vector<std::pair<size_t,Value>> assignments;std::set<size_t> seen;bool changes_vector=false;
    for(auto& [name,literal]:statement.assignments){auto i=column_index(schema,name);if(i==schema.primary)throw Error("unsupported_sql","primary key updates are unsupported");if(!seen.insert(i).second)throw Error("invalid_update","duplicate assignment");assignments.emplace_back(i,convert(literal,schema.columns[i]));}
    for(auto& assignment:assignments)if(schema.vector_column>=0&&assignment.first==size_t(schema.vector_column))changes_vector=true;
    scan_rows(storage,schema,predicates,[&](const Row& original){auto key=row_key(schema.name,std::get<int64_t>(original[schema.primary]));
      if(statement.kind==Statement::Delete){storage.erase(key);if(!schema.vector_index.empty())storage.erase("v/"+key);}
      else{auto row=original;for(auto& [i,value]:assignments)row[i]=value;storage.put(key,encode_row(row));if(changes_vector)write_index(storage,schema,row);}
      ++result.affected_rows;
    });return result;
  }
  if(statement.kind!=Statement::Select)throw Error("unsupported_sql","unsupported SQL statement");
  std::vector<BoundExpression> projection;
  for(auto& expression:statement.projection){
    if(expression.column=="*"&&!expression.distance){for(size_t i=0;i<schema.columns.size();++i)projection.push_back({i,false,{},schema.columns[i].name});}
    else projection.push_back(bind_expression(schema,expression));
  }
  if(projection.empty())throw Error("invalid_query","empty SELECT projection");
  for(auto& expression:projection)result.columns.push_back(expression.name);
  std::vector<BoundOrdering> ordering;Better better;
  for(auto& order:statement.ordering) {
    std::optional<BoundExpression> bound;
    if(!order.expression.distance){for(auto& expression:projection)if(expression.name==order.expression.column){bound=expression;break;}}
    if(!bound)bound=bind_expression(schema,order.expression);
    if(!bound->distance&&schema.columns[bound->column].type==Type::Vector)throw Error("type_mismatch","ORDER BY requires an ordinary column or distance");
    ordering.push_back({*bound,order.descending});better.descending.push_back(order.descending);
  }
  auto limit=statement.limit;Storage* database=&storage;
  bool cache_shape=search_cache_enabled&&limit&&*limit>0&&*limit<=4096&&schema.vector_column>=0&&!ordering.empty()&&ordering.size()<=2&&ordering.front().expression.distance;
  if(cache_shape&&ordering.size()==2&&(ordering[1].expression.distance||ordering[1].expression.column!=schema.primary))cache_shape=false;
  if(cache_shape)for(auto& expression:projection){
    if((!expression.distance&&expression.column!=schema.primary)||(expression.distance&&(expression.column!=ordering.front().expression.column||expression.query!=ordering.front().expression.query)))cache_shape=false;
  }
  if(cache_shape){
    uint64_t fingerprint=schema_fingerprint(schema);
    bool rejected=reject_all_caching||std::find(rejected_schemas.begin(),rejected_schemas.begin()+rejected_count,fingerprint)!=rejected_schemas.begin()+rejected_count;
    if(!rejected&&(!read_cache||read_cache->table!=schema.name||read_cache->fingerprint!=fingerprint)){
      read_cache.reset();
      auto rejected_build=[&]{if(rejected_count<rejected_schemas.size())rejected_schemas[rejected_count++]=fingerprint;else reject_all_caching=true;if(cache_trace)std::fprintf(stderr,"CACHE rejected\n");};
      try{read_cache=std::make_unique<ReadCache>(storage,schema,fingerprint);if(cache_trace)std::fprintf(stderr,"CACHE built rows=%zu bytes=%zu\n",read_cache->keys.size(),read_cache->bytes());}
      catch(const CacheRejected&){rejected_build();}
      catch(const std::bad_alloc&){rejected_build();}
    }
    if(read_cache&&read_cache->table==schema.name&&read_cache->fingerprint==fingerprint&&read_cache->supports(schema,predicates)){
      auto neighbors=std::make_shared<std::vector<ReadCache::Neighbor>>(read_cache->nearest(schema,predicates,ordering.front().expression.query,size_t(*limit),ordering.front().descending,ordering.size()==2&&ordering[1].descending));
      result.each=[neighbors,projection](const auto& callback){for(auto& neighbor:*neighbors){Row row;row.reserve(projection.size());for(auto& expression:projection){if(expression.distance)row.emplace_back(neighbor.distance);else row.emplace_back(neighbor.primary);}callback(row);}};
      return result;
    }
  }
  if(ordering.empty()) {
    result.each=[database,schema,predicates,projection,limit](const auto& callback){uint64_t count=0;if(limit&&!*limit)return;
      try{scan_rows(*database,schema,predicates,[&](const Row& row){Row projected;for(auto& expression:projection)projected.push_back(evaluate(expression,row));callback(projected);++count;if(limit&&count>=*limit)throw Finished{};});}catch(const Finished&){}
    };return result;
  }
  bool compact_index=!schema.vector_index.empty()&&predicates.empty();
  for(auto& expression:projection)if(!expression.distance&&expression.column!=schema.primary)compact_index=false;
  for(auto& order:ordering)if(!order.expression.distance&&order.expression.column!=schema.primary)compact_index=false;
  result.each=[database,schema,predicates,projection,ordering,better,limit,compact_index](const auto& callback){
    if(limit&&!*limit)return;
    Sorter sorter(database->directory(),better,limit);
    auto visit=[&](const Row& row){Entry entry;entry.primary=std::get<int64_t>(row[schema.primary]);for(auto& order:ordering)entry.keys.push_back(evaluate(order.expression,row));
      if(sorter.rejects(entry))return;
      for(auto& expression:projection)entry.projected.push_back(evaluate(expression,row));
      sorter.add(std::move(entry));
    };
    if(compact_index)database->scan("v/"+table_prefix(schema.name),[&](const std::string&,const std::string& bytes){auto indexed=decode_row(bytes);if(indexed.size()!=2)throw Error("corrupt_data","invalid vector index entry");Row row(schema.columns.size());row[schema.primary]=std::move(indexed[0]);row[size_t(schema.vector_column)]=std::move(indexed[1]);visit(row);});
    else scan_rows(*database,schema,predicates,visit);
    sorter.each(callback);
  };
  return result;
}
}
