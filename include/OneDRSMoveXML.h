#ifndef ONE_DRS_MOVE_XML_H_
#define ONE_DRS_MOVE_XML_H_
#include <string>
#include <memory>
#include <libxml/parser.h>
#include <libxml/c14n.h>
namespace one_drs_move_xml
{
// Explicit text escaping: the older native escape_xml helper emits CDATA.
// This closed wire uses ordinary text nodes and rejects DTD/entity declarations.
inline std::string escape(const std::string& value)
{
    std::string result;result.reserve(value.size());
    for(char ch:value)
        switch(ch)
        {
            case '&':result+="&amp;";break;
            case '<':result+="&lt;";break;
            case '>':result+="&gt;";break;
            case '"':result+="&quot;";break;
            case '\'':result+="&apos;";break;
            default:result+=ch;
        }
    return result;
}
inline bool canonical(const std::string& value,std::string& result)
{
    result.clear();
    std::unique_ptr<xmlDoc,decltype(&xmlFreeDoc)> doc(xmlReadMemory(value.data(),static_cast<int>(value.size()),
        nullptr,nullptr,XML_PARSE_NONET|XML_PARSE_NOBLANKS|XML_PARSE_NOERROR|XML_PARSE_NOWARNING),xmlFreeDoc);
    if(!doc||doc->intSubset||doc->extSubset)return false;
    xmlChar* buffer=nullptr;
    const int size=xmlC14NDocDumpMemory(doc.get(),nullptr,XML_C14N_1_0,nullptr,1,&buffer);
    if(size<0||!buffer){if(buffer)xmlFree(buffer);return false;}
    result.assign(reinterpret_cast<const char*>(buffer),static_cast<size_t>(size));xmlFree(buffer);return true;
}
inline bool equivalent(const std::string& actual,const std::string& expected)
{
    // ObjectXML serializes empty leaves as <X/>. Compare canonical trees while
    // retaining every attribute, namespace, child and comment for closed-schema
    // equality; do not confuse lexical empty-tag normalization with tampering.
    std::string left,right;
    return canonical(actual,left)&&canonical(expected,right)&&left==right;
}
}
#endif
