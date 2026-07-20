#include <iostream>
#include <fstream>
#include <sstream>
#include <vector>
#include <iomanip>
#include <cctype>
#include <map>
#include <algorithm>
#include <filesystem>

using namespace std;

// Colors for output
#define RED_TEXT "\033[31m"
#define YELLOW_TEXT "\033[33m"
#define GREEN_TEXT "\033[32m"
#define CYAN_TEXT "\033[36m"
#define RESET_TEXT "\033[0m"

using ByteVec = vector<uint8_t>;

// A "pattern" byte: -1 means wildcard ('??'), 0-255 is a concrete byte value.
using Pattern = vector<int16_t>;

// Added program options structure
struct ProgramOptions {
    bool strictMode = false;
    bool forceMode = false;
};

static string toLower(const string& s) {
    string r = s;
    transform(r.begin(), r.end(), r.begin(), [](unsigned char c) { return tolower(c); });
    return r;
}

static string trim(const string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

uint64_t parseHexOffset(const string& input) {
    string clean = trim(input);
    // Remove 0x if present
    if (clean.size() >= 2 && (clean.substr(0, 2) == "0x" || clean.substr(0, 2) == "0X"))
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

// Parses a byte-pattern string into a Pattern vector. Tokens of "??" (or any
// non-hex two-char group made of '?') become wildcards that match/skip any byte.
Pattern parsePattern(const string& input) {
    Pattern pattern;
    string clean;
    for (char c : input) {
        if (!isspace((unsigned char)c) && c != ':')
            clean += c;
    }

    if (clean.size() % 2 != 0)
        throw runtime_error("Invalid hex byte length");

    for (size_t i = 0; i < clean.size(); i += 2) {
        string tok = clean.substr(i, 2);
        if (tok == "??") {
            pattern.push_back(-1);
        } else {
            uint8_t byte = static_cast<uint8_t>(stoi(tok, nullptr, 16));
            pattern.push_back(byte);
        }
    }
    return pattern;
}

// Legacy helper retained for createPatch() which only deals in concrete bytes.
ByteVec parseHexBytes(const string& input) {
    Pattern p = parsePattern(input);
    ByteVec bytes;
    bytes.reserve(p.size());
    for (auto v : p) {
        if (v < 0)
            throw runtime_error("Wildcard bytes not allowed here");
        bytes.push_back(static_cast<uint8_t>(v));
    }
    return bytes;
}

string patternToString(const Pattern& pattern) {
    stringstream ss;
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (i) ss << " ";
        if (pattern[i] < 0) ss << "??";
        else ss << hex << setw(2) << setfill('0') << (int)pattern[i];
    }
    return ss.str();
}

string bytesToString(const ByteVec& bytes) {
    stringstream ss;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i) ss << " ";
        ss << hex << setw(2) << setfill('0') << (int)bytes[i];
    }
    return ss.str();
}

bool patternMatches(const Pattern& pattern, const ByteVec& actual) {
    if (pattern.size() != actual.size()) return false;
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] >= 0 && (uint8_t)pattern[i] != actual[i]) return false;
    }
    return true;
}

// Reads the full contents of an already-open fstream without disturbing
// the caller's notion of position afterwards (caller should reseek if needed).
ByteVec readAllBytes(fstream& bin) {
    bin.clear();
    bin.seekg(0, ios::end);
    size_t size = bin.tellg();
    ByteVec data(size);
    bin.seekg(0, ios::beg);
    if (size > 0)
        bin.read(reinterpret_cast<char*>(data.data()), size);
    return data;
}

// Finds every offset at which `pattern` matches within `data` (wildcards
// in the pattern match any byte). Overlapping matches are all reported.
vector<size_t> findPatternOffsets(const ByteVec& data, const Pattern& pattern) {
    vector<size_t> matches;
    if (pattern.empty() || data.size() < pattern.size()) return matches;

    for (size_t i = 0; i + pattern.size() <= data.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < pattern.size(); ++j) {
            if (pattern[j] >= 0 && (uint8_t)pattern[j] != data[i + j]) { ok = false; break; }
        }
        if (ok) matches.push_back(i);
    }
    return matches;
}

// Writes `pattern` at `offset` in the stream, skipping wildcard ('??')
// positions so those destination bytes are left untouched.
void writePatternAt(fstream& bin, uint64_t offset, const Pattern& pattern) {
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] < 0) continue; // wildcard: don't touch this byte
        uint8_t byte = static_cast<uint8_t>(pattern[i]);
        bin.seekp(offset + i);
        bin.write(reinterpret_cast<const char*>(&byte), 1);
    }
}

// Splits "OFFSET BYTES" (offset then original/expected bytes, separated by
// the first space/tab/colon) as used by check and patch line left-hand sides.
static void splitOffsetAndBytes(const string& lhs, string& offsetStr, string& bytesStr) {
    string t = trim(lhs);
    size_t space = t.find_first_of(" \t:");
    if (space == string::npos) {
        offsetStr = t;
        bytesStr = "";
    } else {
        offsetStr = t.substr(0, space);
        bytesStr = t.substr(space + 1);
    }
}

bool handleCheckLine(fstream& bin, const string& line, uint64_t baseOffset,
                      const string& offsetPart, const string& expectPart) {
    string offsetStr, junk;
    // The offset is the entire left side up to "==" (no bytes portion here).
    uint64_t offset = baseOffset + parseHexOffset(offsetPart);
    Pattern expected = parsePattern(expectPart);

    ByteVec fileData = readAllBytes(bin);
    if (offset + expected.size() > fileData.size()) {
        cerr << RED_TEXT << "Check offset out of range in line: " << line << RESET_TEXT << endl;
        return false;
    }

    ByteVec actual(fileData.begin() + offset, fileData.begin() + offset + expected.size());

    if (!patternMatches(expected, actual)) {
        cerr << RED_TEXT << "CHECK FAILED at offset 0x" << hex << offset << endl;
        cerr << "  Expected: " << patternToString(expected);
        cerr << "\n  Found:    " << bytesToString(actual);
        cerr << "\nAborting patch for this file." << RESET_TEXT << endl;
        return false;
    }

    cout << GREEN_TEXT << "Check OK at 0x" << hex << offset << RESET_TEXT << endl;
    return true;
}

// Handles "startOffset:endOffset => bytes" range patches. Writes `bytes` at
// every stride-aligned address from start to end inclusive, where stride is
// the byte count of the payload. '??' in the payload leaves that byte alone
// at every write location, same as elsewhere.
void handleRangePatchLine(fstream& bin, const string& line, uint64_t baseOffset,
                           const string& lhs, size_t colonPos, const string& rhs) {
    string startStr = lhs.substr(0, colonPos);
    string endStr = trim(lhs.substr(colonPos + 1));

    uint64_t startOffset = baseOffset + parseHexOffset(startStr);
    uint64_t endOffset   = baseOffset + parseHexOffset(endStr);
    Pattern patchedPattern = parsePattern(rhs);

    if (patchedPattern.empty()) {
        cerr << RED_TEXT << "Range patch has empty byte payload in line: " << line << RESET_TEXT << endl;
        return;
    }

    size_t stride = patchedPattern.size();

    if (endOffset < startOffset) {
        cerr << RED_TEXT << "Range patch end offset is before start in line: " << line << RESET_TEXT << endl;
        return;
    }

    ByteVec fileData = readAllBytes(bin);
    if (endOffset + stride > fileData.size()) {
        cerr << RED_TEXT << "Range patch end offset out of range in line: " << line << RESET_TEXT << endl;
        return;
    }

    uint64_t addr = startOffset;
    int patchCount = 0;
    while (addr <= endOffset) {
        writePatternAt(bin, addr, patchedPattern);
        ++patchCount;
        addr += stride;
    }
    cout << "Range patched " << dec << patchCount << " location(s) from 0x"
         << hex << startOffset << " to 0x" << hex << endOffset << "." << endl;
}

// Returns false only when the whole file's patching should abort (strict-mode failure
// or an out-of-range offset); a plain "skip this line" case returns true.
bool handlePatchLine(fstream& bin, const string& line, uint64_t baseOffset,
                      const string& lhs, const string& rhs, const ProgramOptions& options) {
    string offsetStr, origBytesStr;
    splitOffsetAndBytes(lhs, offsetStr, origBytesStr);

    uint64_t offset = baseOffset + parseHexOffset(offsetStr);
    Pattern originalPattern = parsePattern(origBytesStr);
    Pattern patchedPattern = parsePattern(rhs);

    if (originalPattern.size() != patchedPattern.size()) {
        cerr << RED_TEXT << "Byte size mismatch in line: " << line << RESET_TEXT << endl;
        return true;
    }

    ByteVec fileData = readAllBytes(bin);
    if (offset + originalPattern.size() > fileData.size()) {
        cerr << RED_TEXT << "Patch offset out of range in line: " << line << RESET_TEXT << endl;
        return true;
    }

    ByteVec currentBytes(fileData.begin() + offset, fileData.begin() + offset + originalPattern.size());

    if (!patternMatches(originalPattern, currentBytes)) {
        if (options.strictMode) {
            cerr << RED_TEXT << "STRICT MODE: Mismatch at offset 0x" << hex << offset
                 << ": expected " << patternToString(originalPattern)
                 << " but found " << bytesToString(currentBytes)
                 << " in line: " << line
                 << "\nAborting patch for this file." << RESET_TEXT << endl;
            return false;
        } else if (options.forceMode) {
            cout << YELLOW_TEXT << "FORCE MODE: Mismatch at offset 0x" << hex << offset
                 << ": expected " << patternToString(originalPattern)
                 << " but found " << bytesToString(currentBytes)
                 << "\nForcing patch anyway..." << RESET_TEXT << endl;

            writePatternAt(bin, offset, patchedPattern);
            cout << "Patched offset 0x" << hex << offset << " successfully." << endl;
        } else {
            cerr << RED_TEXT << "Mismatch at offset 0x" << hex << offset
                 << ": expected " << patternToString(originalPattern)
                 << " but found " << bytesToString(currentBytes)
                 << " in line: " << line << RESET_TEXT << endl;
            return true;
        }
    } else {
        writePatternAt(bin, offset, patchedPattern);
        cout << "Patched offset 0x" << hex << offset << " successfully." << endl;
    }
    return true;
}

void handleFindLine(fstream& bin, const string& sourcePart, const string& destPart) {
    Pattern sourcePattern = parsePattern(sourcePart);
    Pattern destPattern = parsePattern(destPart);

    if (sourcePattern.size() != destPattern.size()) {
        cerr << RED_TEXT << "find: source/destination byte length mismatch" << RESET_TEXT << endl;
        return;
    }

    ByteVec fileData = readAllBytes(bin);
    vector<size_t> matches = findPatternOffsets(fileData, sourcePattern);

    if (matches.empty()) {
        cout << YELLOW_TEXT << "find: no matches for pattern: " << patternToString(sourcePattern) << RESET_TEXT << endl;
        return;
    }

    cout << CYAN_TEXT << "find: " << matches.size() << " match(es) for pattern: "
         << patternToString(sourcePattern) << RESET_TEXT << endl;

    for (size_t offset : matches) {
        cout << "  Found at 0x" << hex << offset << endl;
        writePatternAt(bin, offset, destPattern);
        cout << "  Patched offset 0x" << hex << offset << " successfully." << endl;
    }
}

// Handles "base <bytes>" / "base reset". Locates <bytes> in the binary and
// sets baseOffset to that location; subsequent patch/check offsets in the
// patch file are added to baseOffset, until the next base line resets it.
bool handleBaseLine(fstream& bin, const string& arg, uint64_t& baseOffset) {
    string trimmed = trim(arg);
    if (toLower(trimmed) == "reset") {
        baseOffset = 0;
        cout << CYAN_TEXT << "base: reset to 0x0" << RESET_TEXT << endl;
        return true;
    }

    Pattern pattern = parsePattern(trimmed);
    ByteVec fileData = readAllBytes(bin);
    vector<size_t> matches = findPatternOffsets(fileData, pattern);

    if (matches.empty()) {
        cerr << RED_TEXT << "base: pattern not found: " << patternToString(pattern) << RESET_TEXT << endl;
        return false;
    }
    if (matches.size() > 1) {
        cout << YELLOW_TEXT << "base: pattern matched " << matches.size()
             << " locations, using the first (0x" << hex << matches[0] << ")" << RESET_TEXT << endl;
    }

    baseOffset = matches[0];
    cout << CYAN_TEXT << "base: set to 0x" << hex << baseOffset << RESET_TEXT << endl;
    return true;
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

    uint64_t baseOffset = 0;
    string line;
    while (getline(patch, line)) {
        string t = trim(line);
        if (t.empty() || t.substr(0, 1) == "#") continue;

        try {
            string tLower = toLower(t);

            // "base <bytes>" / "base reset" (keyword is case-insensitive)
            if (tLower.rfind("base", 0) == 0 && (t.size() == 4 || isspace((unsigned char)t[4]))) {
                string arg = trim(t.substr(4));
                if (!handleBaseLine(bin, arg, baseOffset)) {
                    return false;
                }
                continue;
            }

            // "find <bytes> => <bytes>" (keyword is case-insensitive)
            if (tLower.rfind("find", 0) == 0 && (t.size() == 4 || isspace((unsigned char)t[4]))) {
                string rest = trim(t.substr(4));
                size_t arrowPos = rest.find("=>");
                if (arrowPos == string::npos) {
                    cerr << RED_TEXT << "Invalid find line (missing '=>'): " << line << RESET_TEXT << endl;
                    continue;
                }
                string sourcePart = rest.substr(0, arrowPos);
                string destPart = rest.substr(arrowPos + 2);
                handleFindLine(bin, sourcePart, destPart);
                continue;
            }

            size_t checkPos = t.find("==");
            size_t arrowPos = t.find("=>");

            if (checkPos != string::npos) {
                string offsetPart = t.substr(0, checkPos);
                string expectPart = t.substr(checkPos + 2);
                if (!handleCheckLine(bin, line, baseOffset, offsetPart, expectPart)) {
                    return false;
                }
                continue;
            }

            if (arrowPos == string::npos) {
                cerr << RED_TEXT << "Invalid patch line: " << line << RESET_TEXT << endl;
                continue;
            }

            string lhs = t.substr(0, arrowPos);
            string rhs = t.substr(arrowPos + 2);

            // Range patch: "startOffset:endOffset => bytes"
            size_t colonPos = lhs.find(':');
            if (colonPos != string::npos) {
                handleRangePatchLine(bin, line, baseOffset, lhs, colonPos, rhs);
                continue;
            }

            if (!handlePatchLine(bin, line, baseOffset, lhs, rhs, options)) {
                return false;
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
        cout << "    - Offset formats accepted: hex with or without 0x, long addresses auto-trimmed\n";
        cout << "    - Byte groups can have or omit spaces, both upper/lowercase are fine\n";
        cout << "    - Use '??' in place of a byte to wildcard it: on the left side it skips\n";
        cout << "      the match check for that byte; on the right side it leaves that byte\n";
        cout << "      untouched instead of writing it\n\n";
        cout << "  - Range patch line (writes a payload repeatedly at every stride-aligned\n";
        cout << "    address from start to end inclusive, where stride = payload byte count):\n";
        cout << "      [startOffset]:[endOffset] => [bytes]\n";
        cout << "    Example:\n";
        cout << "      10059c77c:10059c78c => 1f 20 03 d5\n";
        cout << "    Patches: 10059c77c, 10059c780, 10059c784, 10059c788, 10059c78c\n\n";
        cout << "  - Check line (asserts bytes; aborts this file's patching on failure):\n";
        cout << "      [offset] == [expected_bytes]\n";
        cout << "    Example:\n";
        cout << "      0x1b == 55 6E 67 40\n\n";
        cout << "  - Find line (locates a byte pattern anywhere in the file, may match\n";
        cout << "    multiple times; each match is printed and then patched):\n";
        cout << "      find [source_bytes] => [dest_bytes]\n";
        cout << "    Example:\n";
        cout << "      find 00 aa ca fe de ed => aa aa aa aa 00 00\n";
        cout << "      find 00 ?? ca fe de ?? => aa ?? aa aa aa ??\n\n";
        cout << "  - Base line (finds a byte pattern and sets the offset it's found at as\n";
        cout << "    a base address; subsequent offsets in patch/check lines are relative\n";
        cout << "    to this base, until the next base line or 'base reset'):\n";
        cout << "      base [bytes]\n";
        cout << "      base reset\n";
        cout << "    Example:\n";
        cout << "      base CFFAEDFE" << endl;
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
