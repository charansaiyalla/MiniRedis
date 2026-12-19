#include <iostream>

#include "cli/CLI.hpp"
#include "parser/Parser.hpp"
#include "processor/CommandProcessor.hpp"
#include "storage/StorageEngine.hpp"

int main()
{
    // Declaration order matters: the CLI and processor hold references to the
    // objects above them, and locals are destroyed in reverse order, so every
    // dependency outlives the objects that use it.
    miniredis::storage::StorageEngine storage;
    miniredis::parser::Parser parser;
    miniredis::processor::CommandProcessor processor(storage);
    miniredis::cli::CLI cli(parser, processor, std::cin, std::cout);

    cli.run();
    return 0;
}
