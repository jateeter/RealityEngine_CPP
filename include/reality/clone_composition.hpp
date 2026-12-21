#pragma once
#include "reality/reality.hpp"
#include <cmath>
#include <stdexcept>
#include <set>

namespace reality::clone_composition {
  struct Error : std::runtime_error {
    int status;
    Error(int s,const std::string& m):std::runtime_error(m),status(s) {
    }
  };
  inline long long whole(const Json& v,int status=502) {
    auto n=v.as_number(-1);
    if(!v.is_number()||!std::isfinite(n)||n<0||std::floor(n)!=n||n>9007199254740991.)throw Error(status,"invalid clone integer");
    return static_cast<long long>(n);
  }
  struct Allocation {
    std::string id,envelope;
    long long generation;
    int block,input,inputLength,output,outputLength,fanout,fanoutLength;
    Json rules=Json::Array {
    };
    std::string key() const {
      return id+"/"+std::to_string(generation);
    }
  };
  inline std::vector<Allocation> allocations(const Json& body) {
    if(!body.at("clones").is_array())throw Error(502,"invalid clone allocation response");
    std::vector<Allocation> out;
    std::set<std::string> seen;
    for(const auto& c:body.at("clones").array()) {
      Allocation a;
      a.id=c.at("cloneId").as_string();
      a.envelope=c.at("envelopeId").as_string();
      a.generation=whole(c.at("generation"));
      auto block=whole(c.at("block").at("offset"));
      if(block<20480||block>=86016)throw Error(502,"invalid clone block");
      a.block=static_cast<int>(block);
      if(a.id.empty()||!seen.insert(a.id).second||a.block<20480||a.block>=86016||(a.block-20480)%64||whole(c.at("block").at("length"))!=64)throw Error(502,"invalid clone allocation");
      int* offsets[]= {
        &a.input,&a.output,&a.fanout
      };
      int* lengths[]= {
        &a.inputLength,&a.outputLength,&a.fanoutLength
      };
      const char* roles[]= {
        "input","output","fanout"
      };
      for(int i=0;i<3;i++) {
        auto offset=whole(c.at(roles[i]).at("offset"));
        if(offset!=a.block+16*i)throw Error(502,"invalid clone region");
        *offsets[i]=static_cast<int>(offset);
        auto length=whole(c.at(roles[i]).at("length"));
        if(length>16)throw Error(502,"invalid clone region");
        *lengths[i]=static_cast<int>(length);
        if(*offsets[i]!=a.block+16*i||*lengths[i]>16)throw Error(502,"invalid clone region");
      }
      out.push_back(a);
    }
    return out;
  }
  inline Json generations(const std::vector<Allocation>& cs) {
    Json::Object out;
    for(const auto& c:cs)out[c.id]=static_cast<double>(c.generation);
    return out;
  }
  inline void rules(Allocation& c,const Json& m) {
    Json::Array out;
    const auto& edges=m.at("metadata").at("interconnections");
    if(edges.is_array())for(const auto& e:edges.array()) {
      if(e.at("type").as_string()!="published-domain-bus-producer")continue;
      const auto& rs=e.at("fanoutNormalization");
      if(!rs.is_array()||!e.at("targetInputElements").is_array()||rs.array().size()!=e.at("targetInputElements").array().size())throw Error(422,"missing or invalid fanoutNormalization");
      for(const auto& r:rs.array()) {
        auto n=whole(r.at("outputElement"),422);
        std::string op=r.at("op").as_string();
        if(n>=c.outputLength||(op!="copy"&&op!="eq"&&op!="ne"&&op!="lt"&&op!="lte"&&op!="gt"&&op!="gte")||(op!="copy"&&(!r.at("value").is_number()||!std::isfinite(r.at("value").as_number()))))throw Error(422,"invalid fanout normalization rule");
        out.push_back(r);
      }
    }
    if(out.size()!=static_cast<size_t>(c.fanoutLength))throw Error(422,"fanout normalization width mismatch");
    c.rules=out;
  }
  inline Vector fold(Vector v,const std::vector<Allocation>& cs) {
    const Vector original=v;
    for(const auto& c:cs) {
      if(c.fanoutLength==0) continue;
      v.resize(std::max(v.size(),static_cast<size_t>(c.fanout+c.fanoutLength)),0.);
      int i=0;
      for(const auto& r:c.rules.array()) {
        int n=c.output+whole(r.at("outputElement"),422);
        double x=static_cast<size_t>(n)<original.size()?original[n]:0.;
        if(!std::isfinite(x))throw Error(422,"non-finite clone output");
        std::string op=r.at("op").as_string();
        double b=r.at("value").as_number();
        double y=op=="copy"?x:op=="eq"?x==b:op=="ne"?x!=b:op=="lt"?x<b:op=="lte"?x<=b:op=="gt"?x>b:x>=b;
        v[c.fanout+i++]=y;
      }
    }
    return v;
  }
  inline const Allocation& destination(const Json& b,const std::vector<Allocation>& cs) {
    if(!b.at("cloneId").is_string()||b.at("cloneId").as_string().empty())throw Error(400,"cloneId and generation are required");
    auto g=whole(b.at("generation"),400);
    for(const auto& c:cs) {
      if(c.id!=b.at("cloneId").as_string())continue;
      if(c.generation!=g)throw Error(409,"stale clone generation");
      if(b.object().count("envelopeId")&&b.at("envelopeId").as_string()!=c.envelope)throw Error(409,"clone envelope mismatch");
      if(b.object().count("region")&&(b.at("region").at("offset").as_number(-1)!=c.input||b.at("region").at("length").as_number(-1)!=c.inputLength))throw Error(409,"clone input region mismatch");
      if(!b.at("values").is_array()||b.at("values").array().size()!=static_cast<size_t>(c.inputLength))throw Error(400,"clone completion width or values invalid");
      for(const auto& x:b.at("values").array())if(!x.is_number()||!std::isfinite(x.as_number()))throw Error(400,"clone completion width or values invalid");
      return c;
    }
    throw Error(404,"no live clone");
  }
}
