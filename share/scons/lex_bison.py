# -------------------------------------------------------------------------- #
# Copyright 2002-2026, OpenNebula Project, OpenNebula Systems                #
#                                                                            #
# Licensed under the Apache License, Version 2.0 (the "License"); you may    #
# not use this file except in compliance with the License. You may obtain    #
# a copy of the License at                                                   #
#                                                                            #
# http://www.apache.org/licenses/LICENSE-2.0                                 #
#                                                                            #
# Unless required by applicable law or agreed to in writing, software        #
# distributed under the License is distributed on an "AS IS" BASIS,          #
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.   #
# See the License for the specific language governing permissions and        #
# limitations under the License.                                             #
# -------------------------------------------------------------------------- #

import os
import subprocess
import SCons

############
# BUILDERS #
############


def build_lex(target, source, env):
    src = SCons.Util.to_String(source[0])
    directory, filename = os.path.split(src)
    return subprocess.call(["flex", filename], cwd=directory or ".")


def emitter_lex(target, source, env):
    src = SCons.Util.to_String(source[0])
    (src_name, src_ext) = os.path.splitext(os.path.basename(src))
    target.append(src_name+".h")
    return target, source


def add_lex(environment):
    lex_bld = SCons.Builder.Builder(action=build_lex,
                                    suffix='.cc',
                                    src_suffix='.l',
                                    emitter=emitter_lex)
    environment.Append(BUILDERS={'Lex': lex_bld})


def build_bison(target, source, env):
    src = SCons.Util.to_String(source[0])
    directory, filename = os.path.split(src)
    # The checked-in .hh is a symlink to .h. Renaming it over .h
    # would create a self-referential link on regeneration.
    header = os.path.splitext(filename)[0] + ".h"
    return subprocess.call(["bison", "--defines=" + header, filename],
                           cwd=directory or ".")


def emitter_bison(target, source, env):
    src = SCons.Util.to_String(source[0])
    (src_name, src_ext) = os.path.splitext(os.path.basename(src))
    target.append(src_name+".h")
    return target, source


def add_bison(environment):
    bison_bld = SCons.Builder.Builder(action=build_bison,
                                      suffix='.cc',
                                      src_suffix='.y',
                                      emitter=emitter_bison)
    environment.Append(BUILDERS={'Bison': bison_bld})
