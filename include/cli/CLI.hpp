#pragma once

#include <iosfwd>
#include <string>

#include "parser/Parser.hpp"
#include "processor/CommandProcessor.hpp"

namespace miniredis::cli {

// Interactive read-eval-print loop for MiniRedis.
//
// Reads one command per line from input, parses it with the Parser, executes
// it with the CommandProcessor and writes the result to output. The streams
// are injected (rather than using std::cin / std::cout directly) so the loop
// can be driven by std::stringstream in tests.
//
// Lifetime: every constructor argument is held by reference and is neither
// owned nor copied. All four must outlive this CLI object (at least until
// run() returns).
class CLI {
public:
    CLI(miniredis::parser::Parser& parser,
        miniredis::processor::CommandProcessor& processor,
        std::istream& input,
        std::ostream& output);

    // Prints the welcome banner, then prompts for, executes and answers
    // commands until EXIT is executed or input reaches end-of-file.
    void run();

private:
    // Executes one non-blank line. Returns false if the loop should stop.
    bool handleLine(const std::string& line);

    const miniredis::parser::Parser& parser_;
    miniredis::processor::CommandProcessor& processor_;
    std::istream& input_;
    std::ostream& output_;
};

} // namespace miniredis::cli
