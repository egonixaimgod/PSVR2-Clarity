// a frissito reszei hibas csomagokkal: frissites.exe <munkamappa> <jo.zip> <build>
#include "app/update.hpp"
#include "app/install_state.hpp"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <algorithm>
using namespace nvr::update; namespace fs=std::filesystem;
static int hiba=0; static void kell(bool ok,const char* m){ hiba+=!ok; printf("%s %s\n",ok?"OK   ":"HIBA ",m); }
static std::string be(const fs::path& p){ std::ifstream f(p,std::ios::binary); return {std::istreambuf_iterator<char>(f),{}}; }
static void ki(const fs::path& p,const std::string& s){ fs::create_directories(p.parent_path()); std::ofstream(p,std::ios::binary)<<s; }
int wmain(int c,wchar_t** v){
    const fs::path m=v[1]; const std::string jo=be(v[2]); const int n=_wtoi(v[3]); std::vector<std::wstring> f; int b=0; std::string s;
    const std::string sha(64,'a'), j="{\"tag_name\": \"build-012\",\"assets\":[{\"name\":\"PSVR2Clarity.zip\",\"digest\":\"sha256:"+sha+"\"}]}";
    kell(ParseRelease(j,b,s)&&b==12&&s==sha,"GitHub valasza");
    for(auto& r:{std::string("{}"),std::string("<html>"),"{\"tag_name\":\"v12\""+j.substr(24),"{\"tag_name\":\"build-1x\""+j.substr(24),j.substr(0,24)+"}",std::string(j).replace(j.find(sha),64,"rovid")}) kell(!ParseRelease(r,b,s),"rossz valasz elutasitva");
    kell(Unzip(jo,m/L"a",f)&&Complete(m/L"a",f,n),"jo csomag"); kell(!Complete(m/L"a",f,n+1),"mas build szamu csomag elutasitva");
    auto g=f; g.erase(std::find(g.begin(),g.end(),L"PSVR2Clarity.exe")); kell(!Complete(m/L"a",g,n),"hianyos csomag elutasitva");
    std::string r=jo; r[r.size()/3]^=0x55; kell(!Unzip(r,m/L"b",f),"serult csomag elutasitva"); kell(!Unzip(jo.substr(0,jo.size()/2),m/L"b",f),"csonka csomag elutasitva"); kell(!Unzip("",m/L"b",f),"ures csomag elutasitva");
    for(const char* nev:{"../SVR2Clarity.exe","PSVR2Clarity/../ab","PSVR2Clarity/C:abc","XSVR2Clarity/a.exe"}){ r=jo; const std::string regi="PSVR2Clarity/PSVR2Clarity.exe"; std::string uj=nev; uj.resize(regi.size(),'x'); for(size_t i=0;(i=r.find(regi,i))!=std::string::npos;) r.replace(i,regi.size(),uj); kell(!Unzip(r,m/L"c"/L"d",f),nev); } kell(!fs::exists(m/L"c"/L"SVR2Clarity.exe"),"semmi nem irt ki a mappabol");
    // csere kozben elakad: minden marad a regi
    auto rak=[&]{ fs::remove_all(m/L"p"); fs::remove_all(m/L"u"); for(auto x:{L"PSVR2Clarity.exe",L"layer/x.dll",L"hook/y.dll"}){ ki(m/L"p"/x,"regi"); ki(m/L"u"/x,"uj"); } ki(m/L"u"/L"shaders/uj.cso","uj"); ki(m/L"p"/L"nvngx_dlss.dll","nvidia"); };
    const std::vector<std::wstring> l={L"PSVR2Clarity.exe",L"layer\\x.dll",L"shaders\\uj.cso",L"hook\\y.dll"};
    rak(); HANDLE h=CreateFileW((m/L"p"/L"hook/y.dll").c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    kell(!SwapFiles(m/L"u",m/L"p",l),"zarolt fajl: nem cserel"); CloseHandle(h);
    kell(be(m/L"p/PSVR2Clarity.exe")=="regi"&&be(m/L"p/layer/x.dll")=="regi"&&be(m/L"p/hook/y.dll")=="regi"&&!fs::exists(m/L"p/shaders/uj.cso")&&!fs::exists(m/L"p/layer/x.dll.regi"),"...es minden visszakerult");
    kell(SwapFiles(m/L"u",m/L"p",l)&&be(m/L"p/PSVR2Clarity.exe")=="uj"&&be(m/L"p/layer/x.dll")=="uj"&&be(m/L"p/hook/y.dll")=="uj"&&be(m/L"p/shaders/uj.cso")=="uj"&&be(m/L"p/hook/y.dll.regi")=="regi"&&be(m/L"p/nvngx_dlss.dll")=="nvidia","masodszorra cserel, az NVIDIA DLL marad");
    rak(); fs::remove(m/L"u/hook/y.dll"); kell(!SwapFiles(m/L"u",m/L"p",l)&&be(m/L"p/PSVR2Clarity.exe")=="regi"&&be(m/L"p/hook/y.dll")=="regi"&&be(m/L"p/layer/x.dll")=="regi","hianyzo uj fajl: minden marad a regi");
    printf("hiba: %d\n",hiba); return hiba; }
