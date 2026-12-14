#include "logging.h"
#include "boot_host.h"

namespace mcla::boot {

void BootReportInfo(const char* line)
{
    MCLA_LOG_INFO("{}", line);
}

void BootReportError(const char* line)
{
    MCLA_LOG_ERROR("{}", line);
}

}
