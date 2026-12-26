#include "pb2/archive.hpp"
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <unistd.h>

static std::string read_json(const char* path) {
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), {}};
}

// One process per archive, exactly one second of four-channel data.
int main(int argc, char** argv) {
    if (argc != 3) return 2;
    auto rate = static_cast<uint32_t>(std::stoul(argv[2]));
    int fd = open(argv[1], O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 3;
    std::string result;
    bool ok = pb2::calculate_archive(fd, "OBJ_0001", "S000001", read_json("geometry.json"),
                                     read_json("settings.json"), 729785, 20, 20, rate, rate, result);
    close(fd);
    if (!ok) return 1;
    std::cout << result;
}
