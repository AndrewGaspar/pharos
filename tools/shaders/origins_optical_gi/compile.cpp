// Build with MinGW-w64 and use with the Windows SDK's d3dcompiler_47.dll.
#include <windows.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
int main(int argc,char** argv) {
  if(argc!=4) return 1;
  auto library=LoadLibraryA(argv[1]);
  auto compile=library?reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(library,"D3DCompile")):nullptr;
  if(!compile)return 2;
  std::ifstream input(argv[2],std::ios::binary);
  if(!input)return 3;
  std::string source(std::istreambuf_iterator<char>(input),{});
  ID3DBlob* output=nullptr;
  ID3DBlob* errors=nullptr;
  auto status=compile(source.data(),source.size(),nullptr,nullptr,nullptr,"main","cs_5_0",
                      D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&output,&errors);
  if(errors){fwrite(errors->GetBufferPointer(),1,errors->GetBufferSize(),stderr);errors->Release();}
  if(FAILED(status) || !output)return 4;
  auto file=fopen(argv[3],"wb");
  if(!file){output->Release();return 5;}
  auto size=output->GetBufferSize();
  bool written=fwrite(output->GetBufferPointer(),1,size,file)==size;
  bool closed=fclose(file)==0;
  output->Release();FreeLibrary(library);
  return written && closed ? 0 : 6;
}
