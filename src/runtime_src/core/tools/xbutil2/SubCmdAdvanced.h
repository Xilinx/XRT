// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2020 Xilinx, Inc
// Copyright (C) 2023 Advanced Micro Devices, Inc. All rights reserved.

#ifndef __SubCmdAdvanced_h_
#define __SubCmdAdvanced_h_

#include "tools/common/SubCmd.h"

#include <set>
#include <string>

class SubCmdAdvanced : public SubCmd {
 public:
  virtual void execute(const SubCmdOptions &_options) const;
  void setOptionConfig(const boost::property_tree::ptree &config) override;

 public:
  SubCmdAdvanced(bool _isHidden, bool _isDepricated, bool _isPreliminary);
  virtual ~SubCmdAdvanced() {};

  private:
    bool m_help;
    std::string m_device;
    // Advanced suboptions the device's config does not list. They are removed from m_subOptionOptions.
    std::set<std::string> m_unsupportedSubOptions;
};

#endif

