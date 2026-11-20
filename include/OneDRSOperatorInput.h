#ifndef ONE_DRS_OPERATOR_INPUT_H_
#define ONE_DRS_OPERATOR_INPUT_H_
#include <libxml/parser.h>
#include <algorithm>
#include <climits>
#include <map>
#include <memory>
#include <set>
#include <string>

namespace one_drs_operator
{
inline bool scalar(xmlNodePtr n,std::string& value)
{
    value.clear();
    if(!n||n->type!=XML_ELEMENT_NODE||n->ns||n->nsDef||n->properties)return false;
    for(auto c=n->children;c;c=c->next)
    {
        if(c->type!=XML_TEXT_NODE&&c->type!=XML_CDATA_SECTION_NODE)return false;
        if(c->content)value+=reinterpret_cast<const char*>(c->content);
    }
    return value.size()<=65536;
}
inline bool id_list(const std::string& value)
{
    if(value.empty())return true;
    size_t start=0,count=0;std::set<int> seen;
    while(start<value.size())
    {
        const auto end=value.find(',',start);
        const auto item=value.substr(start,end==std::string::npos?end:end-start);
        if(item.empty()||item.size()>10||!std::all_of(item.begin(),item.end(),[](unsigned char c){return c>='0'&&c<='9';}))return false;
        unsigned long long n=0;for(char c:item)n=n*10+(c-'0');
        if(n>INT_MAX||!seen.insert(static_cast<int>(n)).second||++count>4096)return false;
        if(end==std::string::npos)return true;
        start=end+1;if(start==value.size())return false;
    }
    return true;
}
// The new checked API accepts a closed XML shape. Validate before the legacy
// Template parser can collapse duplicate vector keys or accept extra syntax.
inline bool template_shape(const std::string& raw,bool create,bool role,std::string& error)
{
    const auto fail=[&](){error="Invalid or ambiguous checked native operator XML";return false;};
    if(raw.empty()||raw.size()>65536||raw.find("<!DOCTYPE")!=std::string::npos||raw.find("<!ENTITY")!=std::string::npos)return fail();
    std::unique_ptr<xmlDoc,decltype(&xmlFreeDoc)> doc(
       xmlReadMemory(raw.data(),raw.size(),"operator.xml",nullptr,XML_PARSE_NONET|XML_PARSE_NOERROR|XML_PARSE_NOWARNING),xmlFreeDoc);
    if(!doc||doc->intSubset||doc->extSubset)return fail();
    auto root=xmlDocGetRootElement(doc.get());
    if(!root||root->type!=XML_ELEMENT_NODE||std::string(reinterpret_cast<const char*>(root->name))!="TEMPLATE"||root->ns||root->nsDef||root->properties)return fail();
    std::map<std::string,int> counts;
    for(auto n=root->children;n;n=n->next)
    {
        if(n->type==XML_TEXT_NODE&&xmlIsBlankNode(n))continue;
        if(n->type!=XML_ELEMENT_NODE||n->ns||n->nsDef||n->properties)return fail();
        const std::string name=reinterpret_cast<const char*>(n->name);
        ++counts[name];
        if(name=="ROLE")
        {
            if((!create&&!role)||counts[name]>32)return fail();
            std::set<std::string> keys;std::string value;
            for(auto f=n->children;f;f=f->next)
            {
                if(f->type==XML_TEXT_NODE&&xmlIsBlankNode(f))continue;
                if(!scalar(f,value))return fail();
                const std::string key=reinterpret_cast<const char*>(f->name);
                if(!keys.insert(key).second)return fail();
                if(key=="NAME"){if(value.empty()||value.size()>128)return fail();}
                else if(key=="POLICY"){if(value!="NONE"&&value!="AFFINED"&&value!="ANTI_AFFINED")return fail();}
                else if(key=="HOST_AFFINED"||key=="HOST_ANTI_AFFINED"){if(!id_list(value))return fail();}
                else return fail();
            }
            if(!keys.count("NAME")||!keys.count("POLICY"))return fail();
        }
        else
        {
            if(role)return fail();
            std::string value;if(!scalar(n,value))return fail();
            if(name=="NAME"){if(!create||counts[name]!=1||value.empty()||value.size()>128)return fail();}
            else if(name=="DESCRIPTION"){if(counts[name]!=1||value.size()>2048)return fail();}
            else if(name=="AFFINED"||name=="ANTI_AFFINED"){if(value.empty()||value.size()>4096||counts["AFFINED"]+counts["ANTI_AFFINED"]>1024)return fail();}
            else return fail();
        }
    }
    if(role&&counts["ROLE"]!=1)return fail();
    if(create&&(counts["NAME"]!=1||counts["ROLE"]<1))return fail();
    return true;
}
}
#endif
