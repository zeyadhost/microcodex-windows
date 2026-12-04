#include "../web_fetch.cpp"
#include <fstream>
#include <iostream>
#include <sstream>
using namespace microcodex;


lxb_dom_node_t* findClass(lxb_dom_node_t* node, const std::string_view wanted){
 if(node==nullptr)return nullptr;
 if(node->type==LXB_DOM_NODE_TYPE_ELEMENT&&attribute(node,"class").find(wanted)!=std::string::npos)return node;
 for(auto*c=node->first_child;c;c=c->next)if(auto*x=findClass(c,wanted))return x;
 return nullptr;
}
void dumpTree(lxb_dom_node_t* node,int depth=0){
 if(!node||depth>5)return;
 if(node->type==LXB_DOM_NODE_TYPE_ELEMENT)std::cerr<<std::string(depth*2,' ')<<elementName(node)<<" class="<<attribute(node,"class")<<" direct="<<Renderer::directTextLength(node)<<" dom="<<Renderer::directTextDominated(node)<<" neg="<<negativeMarker(node,true)<<" hidden="<<hiddenElement(node)<<"\n";
 else if(node->type==LXB_DOM_NODE_TYPE_TEXT){auto*t=reinterpret_cast<lxb_dom_text_t*>(node);auto x=normalizedWhitespace(bytesView(t->char_data.data.data,t->char_data.data.length));std::cerr<<std::string(depth*2,' ')<<"text len="<<x.size()<<" "<<x.substr(0,60)<<"\n";}
 for(auto*c=node->first_child;c;c=c->next)dumpTree(c,depth+1);
}


void dumpSmall(lxb_dom_node_t* node,int depth=0){
 if(!node||depth>5)return;
 if(node->type==LXB_DOM_NODE_TYPE_ELEMENT)std::cerr<<std::string(depth*2,' ')<<elementName(node)<<" id="<<attribute(node,"id")<<" class="<<attribute(node,"class")<<" textlen="<<normalizedWhitespace(nodeText(node)).size()<<"\n";
 else if(node->type==LXB_DOM_NODE_TYPE_TEXT){auto*t=reinterpret_cast<lxb_dom_text_t*>(node);auto x=normalizedWhitespace(bytesView(t->char_data.data.data,t->char_data.data.length));if(!x.empty())std::cerr<<std::string(depth*2,' ')<<"text "<<x.size()<<" "<<x.substr(0,45)<<"\n";}
 for(auto*c=node->first_child;c;c=c->next)dumpSmall(c,depth+1);
}

int main(int argc,char**argv){
 if(argc<3)return 2;
 std::ifstream in(argv[1],std::ios::binary);std::ostringstream ss;ss<<in.rdbuf();std::string html=ss.str();
 HtmlDocumentPtr document(lxb_html_document_create());
 auto st=lxb_html_document_parse(document.get(),reinterpret_cast<const lxb_char_t*>(html.data()),html.size());
 std::cerr<<"parse "<<st<<"\n";
 dumpSmall(reinterpret_cast<lxb_dom_node_t*>(lxb_html_document_body_element(document.get())));
 std::vector<std::pair<lxb_dom_node_t*, double>> candidates;
 std::unordered_map<lxb_dom_node_t*, double> candidate_scores;
 analyzeNode(reinterpret_cast<lxb_dom_node_t*>(document.get()), false, candidates, candidate_scores, true);
 if(auto*m=findSemanticMain(reinterpret_cast<lxb_dom_node_t*>(document.get()))){
  std::vector<std::pair<lxb_dom_node_t*, double>> mc;std::unordered_map<lxb_dom_node_t*, double> ms;
  auto stats=analyzeNode(m,false,mc,ms,true);
  std::cerr<<"mainstats text="<<stats.text<<" link="<<stats.link_text<<" punct="<<stats.punctuation<<" score="<<stats.content_score<<" cand="<<mc.size()<<" neg="<<negativeMarker(m,true)<<" hidden="<<hiddenElement(m)<<"\n";
 }
 std::ranges::sort(candidates,[](const auto&a,const auto&b){return a.second>b.second;});
 std::cerr<<"candidates "<<candidates.size()<<"\n";
 for(size_t i=0;i<candidates.size()&&i<20;++i){
  auto*n=candidates[i].first;
  std::cerr<<"cand "<<candidates[i].second<<" "<<elementName(n)<<" id="<<attribute(n,"id")<<" class="<<attribute(n,"class")<<" neg="<<negativeMarker(n,true)<<" text="<<normalizedWhitespace(nodeText(n)).substr(0,90)<<"\n";
 }
 auto* root=chooseContentRoot(document.get(),true);
 std::cerr<<"root "<<elementName(root)<<" id="<<attribute(root,"id")<<" class="<<attribute(root,"class")<<"\n";
 for(auto*n=root;n;n=n->parent)if(n->type==LXB_DOM_NODE_TYPE_ELEMENT)std::cerr<<"parent "<<elementName(n)<<" id="<<attribute(n,"id")<<" class="<<attribute(n,"class")<<" score="<<candidate_scores[n]<<"\n";
 Renderer r{.base_url=argv[2],.keep_comments=true};std::string out;r.renderChildren(root,out);std::cerr<<"render len "<<out.size()<<" sample "<<out.substr(0,240)<<"\n";
 auto*post=findClass(reinterpret_cast<lxb_dom_node_t*>(document.get()),"i1xfwo6n");
 std::cerr<<"post found "<<(post!=nullptr)<<"\n";
 if(post){for(auto*n=post;n&&n->parent;n=n->parent)if(n->type==LXB_DOM_NODE_TYPE_ELEMENT)std::cerr<<"postparent "<<elementName(n)<<" class="<<attribute(n,"class")<<" neg="<<negativeMarker(n,true)<<" hidden="<<hiddenElement(n)<<"\n";dumpTree(post);}
 auto ex=extractHtmlContent(html,argv[2]);std::cerr<<"extract len "<<ex.content.size()<<" sample "<<ex.content.substr(0,240)<<"\n";
}
