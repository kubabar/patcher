#include <iostream>
#include <fstream>
#include <sstream>
#include <vector>
#include <iomanip>
#include <cctype>
#include <map>
#include <filesystem>

using namespace std;

// Colors for output
#define RED_TEXT "\033[31m"
#define YELLOW_TEXT "\033[33m"
#define RESET_TEXT "\033[0m"

using ByteVec = vector<uint8_t>;

// Added program options structure
struct ProgramOptions {
    bool strictMode = false;
    bool forceMode = false;
};

uint64_t parseHexOffset(const string& input) {
    string clean = input;
    // Remove 0x if present
    if (clean.substr(0, 2) == "0x" || clean.substr(0, 2) == "0X")
        clean = clean.substr(2);

    // Trim down to 8 hex digits from right (up to 4.2GB)
    if (clean.size() > 8)
        clean = clean.substr(clean.size() - 8);

    uint64_t offset = 0;
    stringstream ss;
    ss << hex << clean;
    ss >> offset;
    return offset;
}

ByteVec parseHexBytes(const string& input) {
    ByteVec bytes;
    string clean;
    for (char c : input) {
        if (!isspace(c) && c != ':')
            clean += c;
    }

    if (clean.size() % 2 != 0)
        throw runtime_error("Invalid hex byte length");

    for (size_t i = 0; i < clean.size(); i += 2) {
        string byteStr = clean.substr(i, 2);
        uint8_t byte = static_cast<uint8_t>(stoi(byteStr, nullptr, 16));
        bytes.push_back(byte);
    }
    return bytes;
}

bool applyPatch(const string& filename, const string& patchFile, const ProgramOptions& options) {
    fstream bin(filename, ios::in | ios::out | ios::binary);
    if (!bin.is_open()) {
        cerr << RED_TEXT << "Failed to open file: " << filename << RESET_TEXT << endl;
        return false;
    }

    ifstream patch(patchFile);
    if (!patch.is_open()) {
        cerr << RED_TEXT << "Failed to open patch file: " << patchFile << RESET_TEXT << endl;
        return false;
    }

    string line;
    while (getline(patch, line)) {
        if (line.empty() || line.substr(0, 1)=="#") continue;

        try {
            size_t checkPos = line.find("==");
            size_t arrowPos = line.find("=>");

            if (checkPos != string::npos) {
                // Check-only instruction
                string offsetStr = line.substr(0, checkPos);
                string expectStr = line.substr(checkPos + 2);

                uint64_t offset = parseHexOffset(offsetStr);
                ByteVec expected = parseHexBytes(expectStr);

                bin.seekg(0, ios::end);
                size_t fileSize = bin.tellg();
                if (offset + expected.size() > fileSize) {
                    cerr << RED_TEXT << "Check offset out of range in line: " << line << RESET_TEXT << endl;
                    return false;
                }

                bin.seekg(offset);
                ByteVec actual(expected.size());
                bin.read(reinterpret_cast<char*>(actual.data()), expected.size());

                if (actual != expected) {
                    cerr << RED_TEXT << "CHECK FAILED at offset 0x" << hex << offset << endl;
                    cerr << "  Expected: ";
                    for (auto b : expected) cerr << hex << setw(2) << setfill('0') << (int)b << " ";
                    cerr << "\n  Found:    ";
                    for (auto b : actual) cerr << hex << setw(2) << setfill('0') << (int)b << " ";
                    cerr << "\nAborting patch for file: " << filename << RESET_TEXT << endl;
                    return false;
                }

                cout << "Check OK at 0x" << hex << offset << endl;
                continue;
            }

            if (arrowPos == string::npos) {
                cerr << RED_TEXT << "Invalid patch line: " << line << RESET_TEXT << endl;
                continue;
            }

            // Parse patch
            string lhs = line.substr(0, arrowPos);
            string rhs = line.substr(arrowPos + 2);

            size_t space = lhs.find_first_of(" \t:");
            string offsetStr = lhs.substr(0, space);
            string origBytesStr = lhs.substr(space + 1);

            uint64_t offset = parseHexOffset(offsetStr);
            ByteVec originalBytes = parseHexBytes(origBytesStr);
            ByteVec patchedBytes = parseHexBytes(rhs);

            if (originalBytes.size() != patchedBytes.size()) {
                cerr << RED_TEXT << "Byte size mismatch in line: " << line << RESET_TEXT << endl;
                continue;
            }

            bin.seekg(0, ios::end);
            size_t fileSize = bin.tellg();
            if (offset + originalBytes.size() > fileSize) {
                cerr << RED_TEXT << "Patch offset out of range in line: " << line << RESET_TEXT << endl;
                continue;
            }

            bin.seekg(offset);
            ByteVec currentBytes(originalBytes.size());
            bin.read(reinterpret_cast<char*>(currentBytes.data()), originalBytes.size());

            if (currentBytes != originalBytes) {
                if (options.strictMode) {
                    cerr << RED_TEXT << "STRICT MODE: Mismatch at offset 0x" << hex << offset << ": expected ";
                    for (auto b : originalBytes) cerr << hex << setw(2) << setfill('0') << (int)b << " ";
                    cerr << "but found ";
                    for (auto b : currentBytes) cerr << hex << setw(2) << setfill('0') << (int)b << " ";
                    cerr << "in line: " << line;
                    cerr << "\nAborting patch for file: " << filename << RESET_TEXT << endl;
                    return false;
                } else if (options.forceMode) {
                    cout << YELLOW_TEXT << "FORCE MODE: Mismatch at offset 0x" << hex << offset << ": expected ";
                    for (auto b : originalBytes) cout << hex << setw(2) << setfill('0') << (int)b << " ";
                    cout << "but found ";
                    for (auto b : currentBytes) cout << hex << setw(2) << setfill('0') << (int)b << " ";
                    cout << "\nForcing patch anyway..." << RESET_TEXT << endl;
                    
                    bin.seekp(offset);
                    bin.write(reinterpret_cast<const char*>(patchedBytes.data()), patchedBytes.size());
                    cout << "Patched offset 0x" << hex << offset << " successfully." << endl;
                } else {
                    cerr << RED_TEXT << "Mismatch at offset 0x" << hex << offset << ": expected ";
                    for (auto b : originalBytes) cerr << hex << setw(2) << setfill('0') << (int)b << " ";
                    cerr << "but found ";
                    for (auto b : currentBytes) cerr << hex << setw(2) << setfill('0') << (int)b << " ";
                    cerr << "in line: " << line << RESET_TEXT << endl;
                    continue;
                }
            } else {
                bin.seekp(offset);
                bin.write(reinterpret_cast<const char*>(patchedBytes.data()), patchedBytes.size());
                cout << "Patched offset 0x" << hex << offset << " successfully." << endl;
            }
        } catch (exception& e) {
            cerr << RED_TEXT << "Error processing line: " << line << " (" << e.what() << ")" << RESET_TEXT << endl;
        }
    }
    bin.close();
    patch.close();
    return true;
}


bool createPatch(const string& origFile, const string& modFile, const string& patchOut) {
    ifstream orig(origFile, ios::binary);
    ifstream mod(modFile, ios::binary);
    ofstream out(patchOut);

    if (!orig.is_open() || !mod.is_open() || !out.is_open()) {
        cerr << RED_TEXT << "Failed to open input/output file(s) for patch creation." << RESET_TEXT << endl;
        return false;
    }

    // Read both files into memory
    vector<uint8_t> origData((istreambuf_iterator<char>(orig)), {});
    vector<uint8_t> modData((istreambuf_iterator<char>(mod)), {});

    size_t minSize = min(origData.size(), modData.size());

    if (origData.size() != modData.size()) {
        cout << "Files have different sizes. Will generate patch for the common region only ("
             << minSize << " bytes)." << endl;
    }

    bool diffFound = false;
    for (size_t i = 0; i < minSize; ++i) {
        if (origData[i] != modData[i]) {
            size_t start = i;
            vector<uint8_t> origChunk, modChunk;

            while (i < minSize && origData[i] != modData[i]) {
                origChunk.push_back(origData[i]);
                modChunk.push_back(modData[i]);
                ++i;
            }

            out << "0x" << hex << setw(8) << setfill('0') << start << " ";
            for (auto b : origChunk)
                out << hex << setw(2) << setfill('0') << (int)b << " ";
            out << "=> ";
            for (auto b : modChunk)
                out << hex << setw(2) << setfill('0') << (int)b << " ";
            out << "\n";

            diffFound = true;
        }
    }

    if (!diffFound) {
        cout << "No differences found between files." << endl;
    } else {
        cout << "Patch file created: " << patchOut << endl;
    }
    orig.close();
    mod.close();
    out.close();
    return true;
}


int main(int argc, char* argv[]) {
    auto printHelp = []() {
        cout << "Usage:\n";
        cout << "  Patch mode:\n";
        cout << "    ./patcher -p [-s|-f] input_file1 patch_file1 [-p [-s|-f] input_file2 patch_file2 ...]\n";
        cout << "      -s: Strict mode - abort on any byte mismatch at given offset\n";
        cout << "      -f: Force mode - replace bytes even when not matching\n";
        cout << "          Note: -s and -f are mutually exclusive\n";
        cout << "  Create patch:\n";
        cout << "    ./patcher -c original_file modified_file patch_output.txt\n\n";
        cout << "Patch File Format:\n";
        cout << "  - Patch line:\n";
        cout << "      [offset] [original_bytes] => [patched_bytes]\n";
        cout << "    Example:\n";
        cout << "      0x3d4f78 e0 23 07 91 => c0 23 07 91\n";
        cout << "      3D4F78 E023 => C023\n";
        cout << "      0x3D4F78:E023=>C023\n";
        cout << "    - Offset formats accepted: hex with or without 0x, long addresses auto-trimmed\n";
        cout << "    - Byte groups can have or omit spaces, both upper/lowercase are fine\n\n";
        cout << "  - Check line:\n";
        cout << "      [offset] == [expected_bytes]\n";
        cout << "    Example:\n";
        cout << "      0x1b == 55 6E 67 40\n";
        cout << "    - If check fails, patching of that file is aborted" << endl;
    };

    if (argc < 2) {
        printHelp();
        return 1;
    }

    if (string(argv[1]) == "-p") {
        ProgramOptions options;
        int i = 2;
        
        while (i < argc) {
            // Check for options
            options.strictMode = false;
            options.forceMode = false;
            
            if (i < argc && string(argv[i]) == "-s") {
                options.strictMode = true;
                i++;
            } else if (i < argc && string(argv[i]) == "-f") {
                options.forceMode = true;
                i++;
            }
            
            // Need at least two more arguments for input and patch files
            if (i + 1 >= argc) {
                cerr << RED_TEXT << "Not enough arguments after -p option" << RESET_TEXT << endl;
                printHelp();
                return 1;
            }
            
            string inputFile = argv[i];
            string patchFile = argv[i + 1];
            
            // Check if the next flag is -p to process another pair
            if (options.strictMode && options.forceMode) {
                cerr << RED_TEXT << "Error: -s and -f options are mutually exclusive" << RESET_TEXT << endl;
                return 1;
            }
            
            cout << "Applying patch: " << patchFile << " -> " << inputFile;
            if (options.strictMode) cout << " (strict mode)";
            if (options.forceMode) cout << " (force mode)";
            cout << endl;
            
            if (!applyPatch(inputFile, patchFile, options)) {
                cerr << RED_TEXT << "Failed to apply patch: " << patchFile << " -> " << inputFile << RESET_TEXT << endl;
            }
            
            i += 2;
            
            // Check if we have another -p flag
            if (i < argc && string(argv[i]) == "-p") {
                i++;
            } else {
                break;
            }
        }
    } else if (string(argv[1]) == "-c" && argc == 5) {
        createPatch(argv[2], argv[3], argv[4]);
    } else {
        printHelp();
        return 1;
    }

    return 0;
}