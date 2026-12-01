// Builds a tournament-text opening book from a PGN database.
//
//   create-book <base.pgn> [<result.txt>]
//
// Each game contributes at most the first 10 full moves. A book line is the
// longest opening prefix shared by at least two games, named with the ECO tag
// of the earliest game in that group and written as
// "<ECO><TAB><space-separated UCI moves>". Without <result.txt> the book is
// written to standard output.

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "chess/position.hpp"

namespace {

constexpr std::size_t kOpeningPlies = 20;
constexpr std::string_view kTokenDelimiters = "{}[]();$";

bool IsSpace(int value) {
    return value != std::char_traits<char>::eof() &&
           std::isspace(static_cast<unsigned char>(value)) != 0;
}

// std::istream::get()/peek() are virtual and dominate parsing time on large
// PGN databases. A fixed buffer keeps the parser in user code.
class BufferedReader {
public:
    explicit BufferedReader(std::istream& input) : input_(input) {}

    int Peek() {
        if (position_ == size_ && !Fill()) {
            return std::char_traits<char>::eof();
        }
        return static_cast<unsigned char>(buffer_[position_]);
    }

    int Get() {
        const int value = Peek();
        if (value != std::char_traits<char>::eof()) {
            ++position_;
        }
        return value;
    }

    bool Bad() const { return failed_; }

private:
    bool Fill() {
        input_.read(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
        size_ = static_cast<std::size_t>(input_.gcount());
        position_ = 0;
        if (size_ != 0) {
            return true;
        }
        failed_ = input_.bad();
        return false;
    }

    std::istream& input_;
    std::array<char, 64 * 1024> buffer_{};
    std::size_t position_ = 0;
    std::size_t size_ = 0;
    bool failed_ = false;
};

bool IsResult(std::string_view text) {
    return text == "1-0" || text == "0-1" || text == "1/2-1/2" || text == "*";
}

bool IsEco(std::string_view eco) {
    return eco.size() == 3 && eco[0] >= 'A' && eco[0] <= 'E' &&
           eco[1] >= '0' && eco[1] <= '9' && eco[2] >= '0' && eco[2] <= '9';
}

bool EqualsIgnoreCase(std::string_view first, std::string_view second) {
    if (first.size() != second.size()) {
        return false;
    }
    for (std::size_t i = 0; i < first.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(first[i])) !=
            std::tolower(static_cast<unsigned char>(second[i]))) {
            return false;
        }
    }
    return true;
}

// Packs a UCI move into 15 bits so opening prefixes compare and copy cheaply.
bool EncodeUci(std::string_view text, std::uint16_t* encoded) {
    if (text.size() != 4 && text.size() != 5) {
        return false;
    }
    const auto file = [](char value) { return value >= 'a' && value <= 'h'; };
    const auto rank = [](char value) { return value >= '1' && value <= '8'; };
    if (!file(text[0]) || !rank(text[1]) || !file(text[2]) || !rank(text[3])) {
        return false;
    }
    int promotion = 0;
    if (text.size() == 5) {
        switch (static_cast<char>(
            std::tolower(static_cast<unsigned char>(text[4])))) {
            case 'n': promotion = 1; break;
            case 'b': promotion = 2; break;
            case 'r': promotion = 3; break;
            case 'q': promotion = 4; break;
            default: return false;
        }
    }
    *encoded = static_cast<std::uint16_t>(
        (text[0] - 'a') | ((text[1] - '1') << 3) |
        ((text[2] - 'a') << 6) | ((text[3] - '1') << 9) |
        (promotion << 12));
    return true;
}

std::string DecodeUci(std::uint16_t encoded) {
    std::string text;
    text += static_cast<char>('a' + (encoded & 7));
    text += static_cast<char>('1' + ((encoded >> 3) & 7));
    text += static_cast<char>('a' + ((encoded >> 6) & 7));
    text += static_cast<char>('1' + ((encoded >> 9) & 7));
    const int promotion = (encoded >> 12) & 7;
    if (promotion != 0) {
        text += " nbrq"[promotion];
    }
    return text;
}

std::size_t CommonPrefix(const std::vector<std::uint16_t>& first,
                         const std::vector<std::uint16_t>& second) {
    const std::size_t limit = std::min(first.size(), second.size());
    std::size_t length = 0;
    while (length < limit && first[length] == second[length]) {
        ++length;
    }
    return length;
}

bool HasPrefix(const std::vector<std::uint16_t>& moves,
               const std::vector<std::uint16_t>& prefix) {
    if (moves.size() < prefix.size()) {
        return false;
    }
    return std::equal(prefix.begin(), prefix.end(), moves.begin());
}

chess::PieceType SanPiece(char value) {
    switch (static_cast<char>(
        std::toupper(static_cast<unsigned char>(value)))) {
        case 'P': return chess::PieceType::Pawn;
        case 'N': return chess::PieceType::Knight;
        case 'B': return chess::PieceType::Bishop;
        case 'R': return chess::PieceType::Rook;
        case 'Q': return chess::PieceType::Queen;
        case 'K': return chess::PieceType::King;
        default: return chess::PieceType::None;
    }
}

// Resolves SAN against one legal-move list. This is equivalent to the core
// ParseSan for standard PGN, but avoids regenerating legal moves per candidate
// on databases with hundreds of thousands of games.
std::optional<chess::Move> ParseSanMove(
    const chess::Position& position, std::string_view raw,
    const std::vector<chess::Move>& legal) {
    std::string text;
    text.reserve(raw.size());
    for (const char value : raw) {
        text += value == '0' ? 'O' : value;
    }
    while (!text.empty() && (text.back() == '+' || text.back() == '#')) {
        text.pop_back();
    }
    if (text == "O-O") {
        for (const auto& move : legal) {
            if (move.HasFlag(chess::MoveFlag::CastleKing)) {
                return move;
            }
        }
        return std::nullopt;
    }
    if (text == "O-O-O") {
        for (const auto& move : legal) {
            if (move.HasFlag(chess::MoveFlag::CastleQueen)) {
                return move;
            }
        }
        return std::nullopt;
    }
    if (text.size() < 2) {
        return std::nullopt;
    }

    chess::PieceType promotion = chess::PieceType::None;
    const std::size_t equals = text.find('=');
    if (equals != std::string::npos) {
        if (equals + 2 != text.size()) {
            return std::nullopt;
        }
        promotion = SanPiece(text[equals + 1]);
        if (!chess::IsPromotionPiece(promotion)) {
            return std::nullopt;
        }
        text.erase(equals);
    } else if (text.size() >= 3) {
        const chess::PieceType suffix = SanPiece(text.back());
        if (chess::IsPromotionPiece(suffix)) {
            promotion = suffix;
            text.pop_back();
        }
    }
    if (text.size() < 2) {
        return std::nullopt;
    }

    const std::optional<chess::Square> to =
        chess::Square::Parse(std::string_view(text).substr(text.size() - 2));
    if (!to.has_value()) {
        return std::nullopt;
    }

    std::string_view rest(text.data(), text.size() - 2);
    chess::PieceType type = chess::PieceType::Pawn;
    if (!rest.empty() && rest.front() >= 'A' && rest.front() <= 'Z') {
        type = SanPiece(rest.front());
        if (type == chess::PieceType::None) {
            return std::nullopt;
        }
        rest.remove_prefix(1);
    }

    bool capture = false;
    int from_file = -1;
    int from_rank = -1;
    for (const char value : rest) {
        if (value == 'x') {
            capture = true;
        } else if (value >= 'a' && value <= 'h') {
            from_file = value - 'a';
        } else if (value >= '1' && value <= '8') {
            from_rank = value - '1';
        } else {
            return std::nullopt;
        }
    }

    const chess::Move* found = nullptr;
    for (const auto& move : legal) {
        if (move.to != *to || move.promotion != promotion) {
            continue;
        }
        const chess::Piece piece = position.PieceAt(move.from);
        if (piece.IsEmpty() || piece.Type() != type ||
            piece.Color() != position.SideToMove()) {
            continue;
        }
        if (from_file >= 0 && move.from.File() != from_file) {
            continue;
        }
        if (from_rank >= 0 && move.from.Rank() != from_rank) {
            continue;
        }
        if (capture != move.HasFlag(chess::MoveFlag::Capture)) {
            continue;
        }
        if (found != nullptr) {
            return std::nullopt;
        }
        found = &move;
    }
    if (found == nullptr) {
        return std::nullopt;
    }
    return *found;
}

// Tokenizes PGN without loading the database into memory. Comments and
// recursive annotation variations never contribute moves to the main line.
class PgnReader {
public:
    enum class Kind { End, Tag, Move, Error };

    explicit PgnReader(std::istream& input) : input_(input) {}

    Kind Next(std::string* name, std::string* value) {
        name->clear();
        value->clear();
        while (true) {
            const int next = input_.Peek();
            if (next == std::char_traits<char>::eof()) {
                if (input_.Bad()) {
                    return Fail("cannot read input");
                }
                return variation_depth_ == 0
                    ? Kind::End
                    : Fail("unterminated variation");
            }
            if (IsSpace(next)) {
                Get();
            } else if (next == ';' || (next == '%' && column_ == 0)) {
                while (input_.Peek() != '\n' &&
                       input_.Peek() != std::char_traits<char>::eof()) {
                    Get();
                }
            } else if (next == '{') {
                Get();
                while (input_.Peek() != '}' &&
                       input_.Peek() != std::char_traits<char>::eof()) {
                    Get();
                }
                if (input_.Peek() != '}') {
                    return Fail("unterminated comment");
                }
                Get();
            } else if (next == '(') {
                Get();
                ++variation_depth_;
            } else if (next == ')') {
                if (variation_depth_ == 0) {
                    return Fail("unmatched variation closing parenthesis");
                }
                Get();
                --variation_depth_;
            } else if (variation_depth_ != 0) {
                Get();
            } else if (next == '[') {
                return ReadTag(name, value);
            } else if (next == '}' || next == ']') {
                return Fail("unexpected closing delimiter");
            } else if (next == 0x1a || (next < 0x20)) {
                // Some archives end with a DOS EOF byte or stray control
                // characters after the last result.
                Get();
            } else if (next == '$') {
                Get();
                if (input_.Peek() < '0' || input_.Peek() > '9') {
                    return Fail("invalid numeric annotation glyph");
                }
                while (input_.Peek() >= '0' && input_.Peek() <= '9') {
                    Get();
                }
            } else {
                while (true) {
                    const int ch = input_.Peek();
                    if (ch == std::char_traits<char>::eof() || IsSpace(ch) ||
                        kTokenDelimiters.find(static_cast<char>(ch)) !=
                            std::string_view::npos) {
                        break;
                    }
                    *value += static_cast<char>(Get());
                }
                return Kind::Move;
            }
        }
    }

    std::size_t Line() const { return line_; }
    const std::string& Error() const { return error_; }

private:
    int Get() {
        const int ch = input_.Get();
        if (ch == '\n') {
            ++line_;
            column_ = 0;
        } else {
            ++column_;
        }
        return ch;
    }

    void SkipSpace() {
        while (IsSpace(input_.Peek())) {
            Get();
        }
    }

    Kind Fail(const std::string& message) {
        error_ = message;
        return Kind::Error;
    }

    Kind ReadTag(std::string* name, std::string* value) {
        Get();  // '['
        SkipSpace();
        while (input_.Peek() != std::char_traits<char>::eof() &&
               !IsSpace(input_.Peek()) && input_.Peek() != '"' &&
               input_.Peek() != ']') {
            *name += static_cast<char>(Get());
        }
        SkipSpace();
        if (name->empty() || input_.Peek() != '"') {
            return Fail("invalid PGN tag");
        }
        Get();
        while (true) {
            int ch = Get();
            if (ch == std::char_traits<char>::eof() || ch == '\n' || ch == '\r') {
                return Fail("unterminated tag value");
            }
            if (ch == '"') {
                break;
            }
            if (ch == '\\') {
                ch = Get();
                if (ch != '"' && ch != '\\') {
                    return Fail("invalid tag escape");
                }
            }
            *value += static_cast<char>(ch);
        }
        SkipSpace();
        if (input_.Peek() != ']') {
            return Fail("missing tag closing bracket");
        }
        Get();
        return Kind::Tag;
    }

    BufferedReader input_;
    std::size_t line_ = 1;
    std::size_t column_ = 0;
    std::size_t variation_depth_ = 0;
    std::string error_;
};

struct GameLine {
    std::vector<std::uint16_t> moves;
    std::string eco;
    std::size_t order = 0;
};

struct BookLine {
    std::string eco;
    std::vector<std::uint16_t> moves;
    std::size_t order = 0;
};

class BookBuilder {
public:
    bool Read(std::istream& input) {
        // PGN is often exported with a UTF-8 BOM.
        if (input.peek() == 0xef) {
            for (const int byte : {0xef, 0xbb, 0xbf}) {
                if (input.get() != byte) {
                    std::cerr << "create-book: invalid UTF-8 BOM\n";
                    return false;
                }
            }
        }
        PgnReader reader(input);
        std::string name;
        std::string value;
        while (true) {
            const auto kind = reader.Next(&name, &value);
            if (kind == PgnReader::Kind::Error) {
                return Fail(reader, reader.Error());
            }
            if (kind == PgnReader::Kind::End) {
                if (!Finish()) {
                    return false;
                }
                if (games_ == 0) {
                    return Fail(reader, "no games found");
                }
                if (lines_.empty()) {
                    return Fail(reader, "no games with opening moves found");
                }
                Build();
                if (skipped_games_ != 0) {
                    std::cerr << "create-book: skipped " << skipped_games_
                              << " game(s) without a standard opening\n";
                }
                return true;
            }
            if (kind == PgnReader::Kind::Tag) {
                if (has_movetext_ || (name == "Event" && has_tags_)) {
                    if (!Finish()) {
                        return false;
                    }
                }
                has_tags_ = true;
                if (name == "ECO") {
                    eco_ = value;
                } else if (name == "FEN") {
                    fen_ = value;
                } else if (name == "SetUp") {
                    setup_ = value;
                } else if (name == "Variant" &&
                           !EqualsIgnoreCase(value, "Standard") &&
                           !EqualsIgnoreCase(value, "Chess") &&
                           !EqualsIgnoreCase(value, "Normal")) {
                    skip_ = true;
                }
                continue;
            }

            // Move numbers can be joined to SAN (1.e4, 1...e5).
            std::size_t first = 0;
            while (first < value.size() && value[first] >= '0' &&
                   value[first] <= '9') {
                ++first;
            }
            if (first < value.size() && value[first] == '.') {
                while (first < value.size() && value[first] == '.') {
                    ++first;
                }
                value.erase(0, first);
            }
            if (value.empty() || value == "...") {
                continue;
            }
            if (IsResult(value)) {
                if (!Finish()) {
                    return false;
                }
                continue;
            }
            while (!value.empty() && (value.back() == '!' || value.back() == '?')) {
                value.pop_back();
            }
            if (value.empty() || value == "e.p.") {
                continue;
            }
            if (!has_movetext_) {
                position_.SetupInitial();
                if (skip_ || (!fen_.empty() && fen_ != position_.ToFen()) ||
                    (setup_ == "1" && fen_.empty())) {
                    skip_ = true;
                    has_movetext_ = true;
                    continue;
                }
                if (!IsEco(eco_)) {
                    return Fail(reader,
                                "missing or invalid ECO tag (expected A00-E99)");
                }
                has_movetext_ = true;
            }
            if (skip_) {
                continue;
            }
            // Later play can contain illegal moves in engine tournament logs.
            // Only the opening prefix needs SAN conversion and validation.
            if (plies_ == kOpeningPlies) {
                continue;
            }
            const std::vector<chess::Move> legal = position_.LegalMoves();
            const auto move = ParseSanMove(position_, value, legal);
            if (!move.has_value()) {
                return Fail(reader, "illegal or unsupported SAN '" + value +
                    "' at ply " + std::to_string(plies_ + 1));
            }
            position_.MakeMoveAssumeLegal(*move);
            const std::string uci = move->ToUci();
            std::uint16_t encoded = 0;
            if (!EncodeUci(uci, &encoded)) {
                return Fail(reader, "cannot encode move " + uci);
            }
            moves_.push_back(encoded);
            ++plies_;
        }
    }

    bool Write(std::ostream& output) const {
        for (const auto& line : book_) {
            output << line.eco << '\t';
            for (std::size_t i = 0; i < line.moves.size(); ++i) {
                if (i != 0) {
                    output << ' ';
                }
                output << DecodeUci(line.moves[i]);
            }
            output << '\n';
        }
        output.flush();
        return static_cast<bool>(output);
    }

private:
    bool Fail(const PgnReader& reader, const std::string& message) const {
        std::cerr << "create-book: game " << games_ + 1 << ", line "
                  << reader.Line() << ": " << message << '\n';
        return false;
    }

    bool Finish() {
        if (!has_tags_ && !has_movetext_) {
            return true;
        }
        if (!has_movetext_ || skip_) {
            // Forfeit games, non-standard variants and games starting from a
            // custom position have no usable standard-chess opening.
            ++games_;
            ++skipped_games_;
            has_tags_ = false;
            has_movetext_ = false;
            skip_ = false;
            eco_.clear();
            fen_.clear();
            setup_.clear();
            moves_.clear();
            plies_ = 0;
            return true;
        }
        lines_.push_back({std::move(moves_), eco_, games_});
        moves_.clear();
        ++games_;
        has_tags_ = false;
        has_movetext_ = false;
        eco_.clear();
        fen_.clear();
        setup_.clear();
        plies_ = 0;
        return true;
    }

    // A line is stored only when its move sequence occurs in at least two
    // games. Because every game is cut at kOpeningPlies, the useful unit is the
    // longest shared prefix of a group of games, not necessarily a full line.
    void Build() {
        std::vector<std::size_t> sorted(lines_.size());
        std::iota(sorted.begin(), sorted.end(), 0);
        std::sort(sorted.begin(), sorted.end(), [this](std::size_t a, std::size_t b) {
            return lines_[a].moves < lines_[b].moves;
        });

        std::map<std::vector<std::uint16_t>, std::size_t> candidates;
        for (std::size_t i = 0; i + 1 < sorted.size(); ++i) {
            const GameLine& first = lines_[sorted[i]];
            const GameLine& second = lines_[sorted[i + 1]];
            const std::size_t length = CommonPrefix(first.moves, second.moves);
            if (length == 0) {
                continue;
            }
            std::vector<std::uint16_t> prefix(
                first.moves.begin(), first.moves.begin() + length);
            const std::size_t order = std::min(first.order, second.order);
            const auto inserted = candidates.emplace(std::move(prefix), order);
            if (!inserted.second) {
                inserted.first->second = std::min(inserted.first->second, order);
            }
        }

        // Retain only maximal prefixes: a shorter repeated prefix adds no move
        // that a longer repeated prefix does not already contain.
        std::vector<const std::vector<std::uint16_t>*> maximal;
        for (auto it = candidates.begin(); it != candidates.end(); ++it) {
            const auto next = std::next(it);
            if (next != candidates.end() && HasPrefix(next->first, it->first)) {
                continue;
            }
            maximal.push_back(&it->first);
        }

        for (const auto* prefix : maximal) {
            const auto begin = std::lower_bound(
                sorted.begin(), sorted.end(), *prefix,
                [this](std::size_t index,
                       const std::vector<std::uint16_t>& key) {
                    return lines_[index].moves < key;
                });
            std::size_t order = std::numeric_limits<std::size_t>::max();
            std::string eco;
            for (auto it = begin; it != sorted.end() &&
                 HasPrefix(lines_[*it].moves, *prefix); ++it) {
                const GameLine& game = lines_[*it];
                if (game.order < order) {
                    order = game.order;
                    eco = game.eco;
                }
            }
            book_.push_back({std::move(eco), *prefix, order});
        }
        std::sort(book_.begin(), book_.end(),
                  [](const BookLine& a, const BookLine& b) {
                      return a.order < b.order;
                  });
    }

    chess::Position position_;
    std::vector<GameLine> lines_;
    std::vector<BookLine> book_;
    std::size_t games_ = 0;
    std::size_t skipped_games_ = 0;
    std::size_t plies_ = 0;
    bool has_tags_ = false;
    bool has_movetext_ = false;
    bool skip_ = false;
    std::string eco_;
    std::string fen_;
    std::string setup_;
    std::vector<std::uint16_t> moves_;
};

}  // namespace

int main(int argc, char* argv[]) {
    if (argc != 2 && argc != 3) {
        std::cerr << "Usage: create-book <base.pgn> [<result.txt>]\n";
        return 1;
    }
    std::ifstream input(std::filesystem::u8path(argv[1]), std::ios::binary);
    if (!input) {
        std::cerr << "create-book: cannot open input: " << argv[1] << '\n';
        return 1;
    }
    BookBuilder book;
    if (!book.Read(input)) {
        return 1;
    }
    if (argc == 2) {
        if (book.Write(std::cout)) {
            return 0;
        }
    } else {
        std::error_code error;
        if (std::filesystem::equivalent(std::filesystem::u8path(argv[1]),
                                        std::filesystem::u8path(argv[2]), error)) {
            std::cerr << "create-book: input and output must be different files\n";
            return 1;
        }
        std::ofstream output(std::filesystem::u8path(argv[2]));
        if (output && book.Write(output)) {
            output.close();
            if (output) {
                return 0;
            }
        }
    }
    std::cerr << "create-book: cannot write output\n";
    return 1;
}
