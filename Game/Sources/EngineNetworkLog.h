#pragma once

#if defined(_DEBUG) && defined(_WINDOWS)

#include <Windows.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace network
{
    inline std::ofstream& GetEngineNetworkLogFile()
    {
        static auto file = []
            {
                const auto directory = std::filesystem::path("logs")
                    / std::to_string(GetCurrentProcessId());

                std::error_code error;
                std::filesystem::create_directories(directory, error);

                std::ofstream stream;
                if (!error)
                    stream.open(directory / "log.txt", std::ios::out | std::ios::trunc);

                return stream;
            }();

        return file;
    }

    template <typename... Fields>
    void WriteEngineNetworkLog(const Fields&... fields)
    {
        auto& file = GetEngineNetworkLogFile();
        if (!file)
            return;

        (file << ... << fields);
        file << '\n' << std::flush;
    }
}

#endif
