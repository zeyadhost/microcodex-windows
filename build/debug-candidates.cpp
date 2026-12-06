#include "../benchmarks/../web_fetch.cpp"
#include <fstream>
#include <iostream>
using namespace microcodex;
int main(int argc,char**argv){
 std::ifstream in(argv[1],std::ios::binary); std::string html((std::istreambuf_iterator<char>(in)),{});
 HtmlDocumentPtr document(lxb_html_document_create());
 lxb_html_document_parse(document.get(),reinterpret_cast<const lxb_char_t*>(html.data()),html.size());
 for(auto node: document? std::vector<lxb_dom_node_t*>{}:std::vector<lxb_dom_node_t*>{}){}
 std::vector<std::pair<lxb_dom_node_t*,double>> candidates; std::unordered_map<lxb_dom_node_t*,double> scores;
 analyzeNode(reinterpret_cast<lxb_dom_node_t*>(document.get()),false,candidates,scores);
 std::sort(candidates.begin(),candidates.end(),[](auto&a,auto&b){return a.second>b.second;});
 for(size_t i=0;i<std::min<size_t>(15,candidates.size());++i){
  auto*n=candidates[i].first;
  std::cout<<i<<" score="<<candidates[i].second<<" tag="<<elementName(n)<<" class="<<attribute(n,"class")<<" id="<<attribute(n,"id")<<" text="<<normalizedWhitespace(nodeText(n)).substr(0,100)<<"\n";
 }
 auto root=chooseContentRoot(document.get());
 std::cout<<"ROOT tag="<<elementName(root)<<" class="<<attribute(root,"class")<<" id="<<attribute(root,"id")<<"\n";
}
