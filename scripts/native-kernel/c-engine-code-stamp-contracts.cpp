#define main original_contract_main
#include "c-engine-contracts.cpp"
#undef main
#include "c-engine-code-stamps.hpp"
int main() {
    uml::runtime::Context context;
    uml::routing::ActiveRouteScope route{&context,nullptr};
    Fixture f(false);
    f.program({0x91000400,0xd4000001});
    f.memory.set_generation(1);
    pinecone::detail::NativeCodeStamps stamps;
    stamps.generation(1);
    stamps.mapping_sequence(darwin_uml_static_vm_changes(1));
    auto snapshot=stamps.capture(f.memory,code);
    std::uint32_t word{};
    check(f.memory.fetch(code,std::as_writable_bytes(std::span(&word,1))),"initial real fetch");
    check(stamps.record(snapshot)&&stamps.validate(f.memory,code),"initial tracked stamp");
    snapshot=stamps.capture(f.memory,code);
    check(f.memory.fetch(code,std::as_writable_bytes(std::span(&word,1)))&&word==0x91000400,"read old word before publication");
    f.program({0x91001c00,0xd4000001});
    check(!stamps.record(snapshot),"pre/post publication race rejected");
    check(stamps.record_failure()==pinecone::detail::NativeCodeStamps::RecordFailure::publication_race,"race diagnostic classified precisely");
    check(!stamps.validate(f.memory,code),"race cannot overwrite expected old tuple");
    stamps.clear();
    snapshot=stamps.capture(f.memory,code);
    check(f.memory.fetch(code,std::as_writable_bytes(std::span(&word,1)))&&word==0x91001c00,"new word fetched");
    check(stamps.record(snapshot)&&stamps.validate(f.memory,code),"clear then new decode accepted");
    check(darwin_uml_static_vm_map_generation(1,(void*)(code+page),fileno(f.file),page,page,PROT_READ|PROT_EXEC,1,0)==0,"unrelated mapping update");
    f.memory.set_generation(1);
    stamps.mapping_sequence(darwin_uml_static_vm_changes(1));
    check(stamps.validate(f.memory,code),"mapping change reacquires unchanged page");
    auto second=stamps.capture(f.memory,code+page);
    check(stamps.record(second),"second source page tracked");
    check(darwin_uml_static_vm_invalidate_code_generation(1,code+page,page)==0,"second source publication");
    check(!stamps.validate(f.memory,code+page-4),"window checks tracked second page");
    stamps.clear();
    check(stamps.validate(f.memory,code+page-4),"untracked lookahead remains fault free");
    // Metadata-cap proof uses one valid handle with synthetic distinct keys;
    // no guest mapping or code is executed through those synthetic keys.
    auto capped = stamps.capture(f.memory,code);
    for (std::uint64_t n=0; n<65536; ++n) {
        capped.page=code+n*page;
        check(stamps.record(capped),"fill bounded stamp metadata");
    }
    capped.page=code+65536*page;
    check(!stamps.record(capped),"capacity requests restart without eviction");
    check(stamps.record_failure()==pinecone::detail::NativeCodeStamps::RecordFailure::capacity,"capacity diagnostic classified precisely");
    check(stamps.validate(f.memory,code),"capacity retains original proof");
    f.program({0x91000400,0xd4000001});
    check(!stamps.validate(f.memory,code),"capacity does not hide old tuple publication");
    stamps.clear();
    capped=stamps.capture(f.memory,code);
    check(stamps.record(capped),"safe clear permits subsequent fresh record");
    std::puts("Code stamp race/mapping/second-page/cap contracts passed");
}
