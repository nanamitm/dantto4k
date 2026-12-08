#include "config.h"
#include <algorithm>
#include <iostream>
#include <sstream>
#include <stdexcept>

Config config = Config{};

namespace {

std::string trim(const std::string& str) {
    size_t first = str.find_first_not_of(" \t\n\r");
    if (first == std::string::npos) return "";
    size_t last = str.find_last_not_of(" \t\n\r");
    return str.substr(first, last - first + 1);
}

}

Config loadConfig(const std::string& filename) {
     Config config;
     std::ifstream file(filename);
     if (!file.is_open()) {
         throw std::runtime_error("Unable to open config file: " + filename);
     }

     std::string currentSection;
     std::string line;
     bool firstLine = true;

     while (std::getline(file, line)) {
         if (firstLine) {
             firstLine = false;
             if (line.size() >= 3 &&
                 static_cast<unsigned char>(line[0]) == 0xEF &&
                 static_cast<unsigned char>(line[1]) == 0xBB &&
                 static_cast<unsigned char>(line[2]) == 0xBF) {
                 line.erase(0, 3);
             }
         }
         line = trim(line);

         if (line.empty() || line[0] == '#' || line[0] == ';') {
             continue;
         }

         if (line.front() == '[' && line.back() == ']') {
             currentSection = line.substr(1, line.size() - 2);
             currentSection = trim(currentSection);
             continue;
         }

         if (currentSection == "bondriver") {
             size_t equalPos = line.find('=');
             if (equalPos != std::string::npos) {
                 std::string key = trim(line.substr(0, equalPos));
                 std::string value = trim(line.substr(equalPos + 1));

                 if (key == "bondriverPath") {
                     config.bondriverPath = value;
                 }
                 if (key == "passthroughSpaces") {
                     std::stringstream spaces(value);
                     std::string space;
                     while (std::getline(spaces, space, ',')) {
                         space = trim(space);
                         if (space.empty() || space.find_first_not_of("0123456789") != std::string::npos || space.size() > 9) {
                             throw std::runtime_error("passthroughSpaces must be comma separated tuning space numbers");
                         }
                         config.passthroughSpaces.insert(static_cast<uint32_t>(std::stoul(space)));
                     }
                 }
                 if (key == "mmtsDumpPath") {
                     config.mmtsDumpPath = value;
                 }
                 if (key == "decodeDump") {
                     config.decodeDump = (value == "true");
                 }
             }
         }
         if (currentSection == "acas") {
             size_t equalPos = line.find('=');
             if (equalPos != std::string::npos) {
                 std::string key = trim(line.substr(0, equalPos));
                 std::string value = trim(line.substr(equalPos + 1));

                 if (key == "smartCardReaderName") {
                     config.smartCardReaderName = value;
                 }
                 if (key == "casProxyServer") {
                     config.casProxyServer = value;
                 }
                 if (key == "customWinscardDLL") {
                     config.customWinscardDLL = value;
                 }
                 if (key == "enableEmm") {
                     config.enableEmm = (value == "true");
                 }
             }
         }
         if (currentSection == "audio") {
             size_t equalPos = line.find('=');
             if (equalPos != std::string::npos) {
                 std::string key = trim(line.substr(0, equalPos));
                 std::string value = trim(line.substr(equalPos + 1));

                 if (key == "disableADTSConversion") {
                     if (value == "true") {
                         config.disableADTSConversion = true;
                     }
                 }
             }
         }
         if (currentSection == "epg") {
             size_t equalPos = line.find('=');
             if (equalPos != std::string::npos) {
                 std::string key = trim(line.substr(0, equalPos));
                 std::string value = trim(line.substr(equalPos + 1));

                 if (key == "convertResolutionGaiji") {
                     config.convertResolutionGaiji = (value != "false");
                 }
             }
         }
         if (currentSection == "appdata") {
             size_t equalPos = line.find('=');
             if (equalPos != std::string::npos) {
                 std::string key = trim(line.substr(0, equalPos));
                 std::string value = trim(line.substr(equalPos + 1));

                 if (key == "enable") {
                     config.appDataTransport = (value != "false");
                 }
                 else if (key == "itemResendInterval") {
                     try {
                         config.appDataItemResendSeconds = std::max(1, std::stoi(value));
                     }
                     catch (const std::exception&) {
                     }
                 }
             }
         }
         if (currentSection == "subtitle") {
             size_t equalPos = line.find('=');
             if (equalPos != std::string::npos) {
                 std::string key = trim(line.substr(0, equalPos));
                 std::string value = trim(line.substr(equalPos + 1));

                 if (key == "debugLogPath") {
                     config.subtitleDebugLogPath = value;
                 }
                 else if (key == "drcsFallbackFont") {
                     config.drcsFallbackFont = value;
                 }
             }
         }
     }

     file.close();
     return config;
}
