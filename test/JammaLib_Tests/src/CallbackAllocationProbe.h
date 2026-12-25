#pragma once

#ifdef _DEBUG
#include <atomic>
#include <crtdbg.h>

class CallbackAllocationProbe
{
public:
	CallbackAllocationProbe()
	{
		Allocations=0u; Frees=0u;
		Previous.store(_CrtSetAllocHook(&Hook),std::memory_order_release);
		Armed=true;
	}
	~CallbackAllocationProbe() { Armed=false; _CrtSetAllocHook(Previous.load(std::memory_order_acquire)); }
	static thread_local std::size_t Allocations, Frees;
private:
	static thread_local bool Armed;
	static std::atomic<_CRT_ALLOC_HOOK> Previous;
	static int Hook(int type,void* data,std::size_t size,int block,long request,const unsigned char* file,int line)
	{
		if(Armed) { if(type==_HOOK_ALLOC||type==_HOOK_REALLOC) ++Allocations; if(type==_HOOK_FREE) ++Frees; }
		const auto previous=Previous.load(std::memory_order_acquire);
		return previous ? previous(type,data,size,block,request,file,line) : 1;
	}
};
inline thread_local bool CallbackAllocationProbe::Armed=false;
inline thread_local std::size_t CallbackAllocationProbe::Allocations=0u;
inline thread_local std::size_t CallbackAllocationProbe::Frees=0u;
inline std::atomic<_CRT_ALLOC_HOOK> CallbackAllocationProbe::Previous{nullptr};

#endif
