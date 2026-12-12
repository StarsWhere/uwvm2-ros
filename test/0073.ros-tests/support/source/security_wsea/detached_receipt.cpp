// Exercise the production receipt after an independently stored signature changes.
#include <uwvm2/utils/security/wsea.h>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char** argv)
{
    namespace wsea = uwvm2::utils::security::wsea;
    if(argc!=5) { return 64; }
    auto selected{wsea::select_module(argv[2],argv[1],argv[3])};
    if(!selected) { return 2; }
    ::std::ifstream file(argv[2],::std::ios::binary);
    if(!file) { return 66; }
    ::std::vector<char> image{::std::istreambuf_iterator<char>{file},{}};
    auto bytes{reinterpret_cast<::std::byte const*>(image.data())};
    auto verified{wsea::verify_module(argv[2],bytes,image.size())};
    if(!verified || !verified.authorization || !verified.authorization->matches(bytes,image.size())) { return 3; }
    ::std::ofstream attachment(argv[4],::std::ios::binary | ::std::ios::app);
    attachment.put('x');
    attachment.close();
    return verified.authorization->matches(bytes,image.size()) ? 4 : 0;
}
