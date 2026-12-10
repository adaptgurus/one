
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
#--------------------------------------------------------------------------- #

# Offline onedb patch. The existing OneDB patch owner checks oned is stopped
# and takes its backup before invoking this patch. Do not drop or recreate an
# existing journal: its rows are original native allocation custody.
module OneDBPatch
    def is_hot_patch(_ops)
        false
    end

    def check_db_version(_ops)
        version = read_db_version
        unless ['7.4.0', '7.6.0'].include?(version[:local_version])
            raise 'LayerSentry GPU create claims require a qualified native 7.4/7.6 database'
        end
    end

    def patch(_ops)
        @db.run('CREATE TABLE IF NOT EXISTS ls_v7_gpu_create_claims (' \
                'uid INTEGER NOT NULL, gid INTEGER NOT NULL, ' \
                'create_id CHAR(32) NOT NULL, request_hash CHAR(64) NOT NULL, ' \
                'vm_id INTEGER NOT NULL, PRIMARY KEY(uid,create_id))')
        columns = @db.schema(:ls_v7_gpu_create_claims)
        unless columns.map(&:first) == [:uid,:gid,:create_id,:request_hash,:vm_id] &&
               columns.select { |_,meta| meta[:primary_key] }.map(&:first) == [:uid,:create_id] &&
               columns.all? { |_,meta| meta[:allow_null] == false }
            raise 'Existing native GPU claim journal schema is incompatible'
        end
        true
    end
end
