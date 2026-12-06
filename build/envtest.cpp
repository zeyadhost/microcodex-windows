#include <cstdlib>
#include <cstdio>
#include <filesystem>
int main(){for(const char* n:{"ProgramFiles","PROGRAMFILES","ProgramFiles(x86)","LOCALAPPDATA"}){const char* v=std::getenv(n);std::printf("%s=%s\n",n,v?v:"null");}std::printf("exists=%d\n",std::filesystem::exists(R"(C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe)"));}
