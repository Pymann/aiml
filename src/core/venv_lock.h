// venv_lock.h — a venv that is being changed cannot be used (spec/68 §17).
//
// Two empty files under <venv>/.lock/, locked with flock(2):
//   change  exclusive: somebody changes the venv.  Everybody who starts passes here first.
//   use     shared: an aiml that runs.  Exclusive: nobody but the one who changes it.
// The kernel drops the locks with the process, however it ends: a killed update leaves none.
#pragma once
#include <filesystem>
#include <string>

namespace aiml {
namespace venv {

// F68-200: this process uses the venv until it ends.  While the venv is being changed, it says
// so and waits.  true: it had to wait, so the files it was started from may be old ones.
bool useVenv(const std::filesystem::path& root);

// F68-201: this process changes the venv while the object lives.  The constructor waits for
// those who use it; ok() is false, with why(), when they did not end in time.  An object made
// while another one lives does nothing.
class VenvChange {
public:
    VenvChange(const std::filesystem::path& root, const std::string& what);
    ~VenvChange();
    VenvChange(const VenvChange&) = delete;
    VenvChange& operator=(const VenvChange&) = delete;
    bool ok() const { return m_why.empty(); }
    const std::string& why() const { return m_why; }

private:
    bool m_outer = false;
    std::filesystem::path m_root;
    std::string m_why;
};

}  // namespace venv
}  // namespace aiml
