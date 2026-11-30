#!/usr/bin/env ruby
# Isolated fixture only; never connects to a daemon or production database.
$LOAD_PATH.unshift(File.expand_path('../../src/onedb', __dir__))
require 'onedb_backend'
require 'minitest/autorun'
require 'sqlite3'

class NativeDatabaseCustodyTest < Minitest::Test
  def setup
    @db = Sequel.sqlite
    @db.create_table(:system_attributes) do
      String :name, primary_key: true
      String :body, text: true
    end
    [:user_quotas, :group_quotas].each do |name|
      @db.create_table(name) { String :body, text: true }
    end
    @backend = OneDBBacKEnd.new
    @backend.instance_variable_set(:@db, @db)
  end

  def teardown
    @db.disconnect
  end

  def state(phase: 'STABLE', lease: 'NONE', action: 'NONE', cleanup: 'NONE')
    "<ONE_DRS_ADMISSION_STATE><VERSION>2</VERSION><PHASE>#{phase}</PHASE>" +
      "<UNCERTAINTY>NONE</UNCERTAINTY><LEASE><STATE>#{lease}</STATE>" +
      "<ACTION><STATE>#{action}</STATE><CLEANUP><STATE>#{cleanup}</STATE>" +
      "</CLEANUP></ACTION></LEASE></ONE_DRS_ADMISSION_STATE>"
  end

  def insert_state(body)
    @db[:system_attributes].insert(name: 'ONE_DRS_MATERIAL_ADMISSION_V1', body: body)
  end

  def refused
    assert_raises(OneDRSCustodyRefusal) { @backend.check_onedrs_repair_custody }
  end

  def test_empty_and_idle_state_remain_available
    @backend.check_onedrs_repair_custody
    insert_state(state)
    @backend.check_onedrs_repair_custody
  end

  def test_each_original_custody_key_is_retained
    %w[ONE_DRS_MOVE_V1_42 ONE_DRS_SHARED_SECURITY_V1_42_7
       ONE_DRS_FENCED_RECOVERY_V1_abc_42 ONE_DRS_OPERATOR_PUBLICATIONS_V1].each do |key|
      @db[:system_attributes].insert(name: key, body: '<ORIGINAL/>')
      refused
      assert_equal '<ORIGINAL/>', @db[:system_attributes].where(name: key).get(:body)
      @db[:system_attributes].where(name: key).delete
    end
  end

  def test_quota_receipt_and_unreadable_body_refuse
    [:user_quotas, :group_quotas].each do |table|
      ['<QUOTAS><ONEDRS_RUNNING_RELEASES /></QUOTAS>', nil].each do |body|
        @db[table].insert(body: body)
        refused
        assert_equal 1, @db[table].count
        @db[table].delete
      end
    end
  end

  def test_unknown_active_exact_and_malformed_state_refuse
    [state(phase: 'UNKNOWN'), state(lease: 'ACTIVE'), state(action: 'RECOVERY_REQUIRED'),
     state(cleanup: 'DISPATCHED'), state.sub('</ONE_DRS_ADMISSION_STATE>',
        '<EXACT_WRITE/></ONE_DRS_ADMISSION_STATE>'), '<broken'].each do |body|
      insert_state(body)
      refused
      assert_equal body, @db[:system_attributes].get(:body)
      @db[:system_attributes].delete
    end
  end

  def test_schema_read_failure_is_not_absence
    inaccessible = Object.new
    def inaccessible.tables
      raise IOError, 'unavailable fixture metadata'
    end
    @backend.instance_variable_set(:@db, inaccessible)
    refused
  end
end
