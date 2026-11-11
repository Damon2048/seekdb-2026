#include "engine.hpp"
#include "json.hpp"
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <signal.h>
#include <unistd.h>

namespace {
volatile sig_atomic_t stopping=0;
void stop(int) {stopping=1;}
struct TransportError : std::runtime_error { using std::runtime_error::runtime_error; };
void write_all(int fd,const char* bytes,size_t size) {
  while(size) {auto n=::write(fd,bytes,size);if(n<0&&errno==EINTR)continue;if(n<=0)throw TransportError("output write failed");bytes+=n;size-=size_t(n);}
}
void emit(const std::string& line) {write_all(STDOUT_FILENO,line.data(),line.size());write_all(STDOUT_FILENO,"\n",1);}
// Bounded-memory response assembly: errors are detected before any output.
class Response {
  FILE* file=nullptr;
  size_t size=0;
 public:
  explicit Response(const std::filesystem::path& directory) {
    std::string name=(directory/"response-XXXXXX").string();std::vector<char> path(name.begin(),name.end());path.push_back(0);
    int fd=::mkstemp(path.data());if(fd<0)throw mvdb::Error("io_error","cannot create response file");
    ::unlink(path.data());file=::fdopen(fd,"w+b");if(!file){::close(fd);throw mvdb::Error("io_error","cannot open response file");}
  }
  ~Response(){if(file)std::fclose(file);}
  void add(const std::string& bytes) {
    if(bytes.size()>16*1024*1024-size)throw mvdb::Error("result_too_large","response exceeds 16 MiB");
    if(std::fwrite(bytes.data(),1,bytes.size(),file)!=bytes.size())throw mvdb::Error("io_error","cannot write response file");
    size+=bytes.size();
  }
  void publish() {
    if(std::fflush(file)!=0||::fseek(file,0,SEEK_SET)!=0)throw mvdb::Error("io_error","cannot rewind response file");
    std::array<char,65536> bytes{};size_t n;
    while((n=std::fread(bytes.data(),1,bytes.size(),file)))write_all(STDOUT_FILENO,bytes.data(),n);
    if(std::ferror(file))throw TransportError("cannot finish publishing response file");
    write_all(STDOUT_FILENO,"\n",1);
  }
};
class Input {
  std::string buffer;
 public:
  bool next(std::string& line) {
    while(!stopping) {
      auto end=buffer.find('\n');if(end!=std::string::npos){line=buffer.substr(0,end);buffer.erase(0,end+1);return true;}
      char bytes[65536];auto n=::read(STDIN_FILENO,bytes,sizeof(bytes));
      if(n<0&&errno==EINTR)continue;
      if(n<0)throw std::runtime_error("input read failed");
      if(!n){if(buffer.empty())return false;line=std::move(buffer);buffer.clear();return true;}
      buffer.append(bytes,size_t(n));if(buffer.size()>16*1024*1024)throw mvdb::Error("invalid_request","request exceeds 16 MiB");
    }
    return false;
  }
};
}
int main(int argc,char** argv) {
  struct sigaction action{};action.sa_handler=stop;sigemptyset(&action.sa_mask);sigaction(SIGTERM,&action,nullptr);sigaction(SIGINT,&action,nullptr);signal(SIGPIPE,SIG_IGN);
  try {
    const char* env=std::getenv("VECTORDB_DATA_DIR");std::filesystem::path directory=env&&*env?env:"/data";
    size_t cache=4*1024*1024;
    for(int i=1;i<argc;++i){std::string arg=argv[i];
      if(arg=="--data-dir"&&i+1<argc)directory=argv[++i];
      else if(arg=="--cache-bytes"&&i+1<argc){std::string v=argv[++i];uint64_t parsed=0;auto r=std::from_chars(v.data(),v.data()+v.size(),parsed);if(r.ec!=std::errc{}||r.ptr!=v.data()+v.size()||parsed<65536||parsed>256*1024*1024)throw std::runtime_error("invalid cache budget");cache=size_t(parsed);}
      else if(arg=="--help"){std::cerr<<"minivectordb [--data-dir PATH] [--cache-bytes BYTES]\n";return 0;}
      else throw std::runtime_error("unknown argument: "+arg);
    }
    mvdb::Engine engine(directory,cache);emit("{\"type\":\"ready\"}");
    Input input;std::string line;
    while(input.next(line)) {
      std::string id="null";
      bool write_acknowledgement=false;
      try {
        auto request=mvdb::json::Parser(line).parse();if(request.kind!='{')throw mvdb::Error("invalid_request","request must be an object");
        id=mvdb::json::field(request,"id").raw;auto op=mvdb::json::string_field(request,"op");
        if(op=="shutdown"){engine.close();write_acknowledgement=true;emit("{\"id\":"+id+",\"ok\":true}");return 0;}
        if(op!="execute")throw mvdb::Error("unsupported_op","expected execute or shutdown");
        auto mode=request.fields.count("search_mode")?mvdb::json::string_field(request,"search_mode"):"exact";
        if(mode!="exact"&&mode!="ann")throw mvdb::Error("invalid_request","search_mode must be exact or ann");
        auto result=engine.execute(mvdb::json::string_field(request,"sql"),mode);
        if(result.columns.empty()) {
          // A committed write must not become a reported SQL failure because
          // allocating an unrelated result spool fails. Transport failure after
          // execution terminates the connection with an ambiguous acknowledgement.
          write_acknowledgement=true;
          emit("{\"id\":"+id+",\"ok\":true,\"affected_rows\":"+std::to_string(result.affected_rows)+"}");
          continue;
        }
        Response response(directory);response.add("{\"id\":"+id+",\"ok\":true");
        {
          response.add(",\"columns\":[");bool first=true;for(auto& name:result.columns){if(!first)response.add(",");first=false;response.add(mvdb::json::quote(name));}
          response.add("],\"rows\":[");first=true;
          result.each([&](const mvdb::Row& row){if(!first)response.add(",");first=false;response.add("[");bool cell=true;for(auto& value:row){if(!cell)response.add(",");cell=false;response.add(mvdb::json::value(value));}response.add("]");});response.add("]");
        }
        response.add("}");response.publish();
      } catch(const TransportError&) {throw;}
      catch(const mvdb::Error& error) {
        if(write_acknowledgement)throw;
        emit("{\"id\":"+id+",\"ok\":false,\"error\":{\"code\":"+mvdb::json::quote(error.code)+",\"message\":"+mvdb::json::quote(error.what())+"}}");
      }
      catch(const std::exception& error){
        if(write_acknowledgement)throw;
        emit("{\"id\":"+id+",\"ok\":false,\"error\":{\"code\":\"execution_error\",\"message\":"+mvdb::json::quote(error.what())+"}}");
      }
    }
    engine.close();return 0;
  } catch(const std::exception& error) {std::cerr<<"fatal: "<<error.what()<<'\n';return 1;}
}
