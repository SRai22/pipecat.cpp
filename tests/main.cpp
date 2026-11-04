// Every test_*.cpp in this folder is compiled into one runner.
#define BOOST_TEST_MODULE pipecat
#ifdef PIPECAT_BOOST_TEST_INCLUDED
#include <boost/test/included/unit_test.hpp>
#else
#include <boost/test/unit_test.hpp>
#endif
