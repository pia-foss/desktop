require_relative 'src/piactl'
require_relative 'src/splittunnel'
require_relative 'src/systemutil'
require_relative 'src/nethelp'

describe "Split tunnel" do
    before(:all) do
        if SystemUtil.macos?
            skip("Split tunnel does not work on MacOS")
        end
        @os = SystemUtil.os
        @only_vpn_query, @bypass_vpn_query, @control_query = SplitTunnel.get_queries(@os)
    end
    [:bypassVpn,:useVpn].each do |defaultTunnelAction|
    # Loop through twice with the different default split tunnel states
        describe "when split tunneling by IP (#{defaultTunnelAction})" do
            before(:all) do
                # Switch on split tunneling with all apps using vpn by default
                SplitTunnel.setup_split_tunnel_default_route(defaultTunnelAction)
                @use_vpn_ip, @bypass_vpn_ip = SplitTunnel.resolve_url_for_split_tunnelling
                SplitTunnel.bypass_vpn_for_ip("#{@bypass_vpn_ip}")
                # Disconnect and reconnect if VPNIP is returning local IP
                # Workaround for a bug on linux, to be removed and replaced with   
                # standard connect once the linux bug has been fixed.
                Retriable.run(attempts: 3, delay: 0.2, expect: true) { 
                    PiaCtl.disconnect 
                    PiaCtl.connect 
                    PiaCtl.get("pubip") != PiaCtl.get_vpn_ip
                }                
                @vpn_ip = PiaCtl.get_vpn_ip
            end
        
            it "IP saved in settings will bypassVpn, otherwise #{defaultTunnelAction}", :aggregate_failures do
                use_vpn_curl_result = SplitTunnel.curl_for_ip_via_route(@use_vpn_ip)
                # Depends on whether split tunnel is set to bypass/use VPN by default
                if defaultTunnelAction == :useVpn
                    expect(use_vpn_curl_result).to eq(@vpn_ip)
                elsif defaultTunnelAction == :bypassVpn
                    expect(use_vpn_curl_result).not_to eq(@vpn_ip)
                end

                bypass_vpn_curl_result = Retriable.run(attempts: 3, delay: 0.5, expect: proc {|result| result != @vpn_ip}) { SplitTunnel.curl_for_ip_via_route(@bypass_vpn_ip) }
                # Should always bypass regardless of default setting
                expect(bypass_vpn_curl_result).not_to eq(@vpn_ip)
            end
        end
        describe "When split tunneling by app (#{defaultTunnelAction})" do
            it "When connected to VPN", :aggregate_failures do
                skip("Skipping until linux CI issues are fixed for arm VMs") if SystemUtil.linux? && SystemUtil.arch == :arm64
                SplitTunnel.setup_split_tunnel_default_route(defaultTunnelAction)
                SplitTunnel.set_app_split_tunnel_rule(@os)
                # Disconnect and reconnect if VPNIP is returning local IP
                # Workaround for a bug on linux, to be removed and replaced with   
                # standard connect once the linux bug has been fixed.
                Retriable.run(attempts: 3, delay: 0.2, expect: true) { 
                    PiaCtl.disconnect 
                    PiaCtl.connect 
                    PiaCtl.get("pubip") != PiaCtl.get_vpn_ip
                }
    
                vpn_ip = PiaCtl.get_vpn_ip
    
                # An app not specified in split tunnel rules should follow default rules
                if defaultTunnelAction == :useVpn
                    control_result = Retriable.run(attempts: 5, delay: 1, expect: vpn_ip) { SplitTunnel.check_ip(@control_query) }
                    expect(control_result).to eq(vpn_ip)
                elsif defaultTunnelAction == :bypassVpn
                    control_result = Retriable.run(attempts: 5, delay: 1, expect: proc {|result| result != vpn_ip}) { SplitTunnel.check_ip(@control_query)}
                    expect(control_result).not_to eq(vpn_ip)
                end

                # An app added to use "Only VPN" should always connect to VPN
                only_vpn_result = Retriable.run(attempts: 5, delay: 1, expect: vpn_ip) { SplitTunnel.check_ip(@only_vpn_query) }
                expect(only_vpn_result).to eq(vpn_ip)

                # An app added to "Bypass VPN" should never connect to VPN
                bypass_vpn_result = Retriable.run(attempts: 5, delay: 1, expect: proc {|result| result != vpn_ip}) { SplitTunnel.check_ip(@bypass_vpn_query) }
                expect(bypass_vpn_result).not_to eq(vpn_ip)
            end
            it "When split tunnel is turned off and on while connected", :aggregate_failures do
                skip("Skipping until linux CI issues are fixed for arm VMs") if SystemUtil.linux? && SystemUtil.arch == :arm64
                SplitTunnel.setup_split_tunnel_default_route(defaultTunnelAction)
                SplitTunnel.set_app_split_tunnel_rule(@os)
                # Disconnect and reconnect if VPNIP is returning local IP
                # Workaround for a bug on linux, to be removed and replaced with   
                # standard connect once the linux bug has been fixed.
                Retriable.run(attempts: 3, delay: 0.2, expect: true) { 
                    PiaCtl.disconnect 
                    PiaCtl.connect 
                    PiaCtl.get("pubip") != PiaCtl.get_vpn_ip
                }
                vpn_ip = PiaCtl.get_vpn_ip

                # The rules are still in the settings while split tunnel is off, but they don't apply
                PiaCtl.set_unstable("splitTunnelEnabled", false)
                # If the VPN didn't have the default route, it only gets it after reconnecting
                if defaultTunnelAction == :useVpn
                    bypass_vpn_result = Retriable.run(attempts: 5, delay: 1, expect: vpn_ip) { SplitTunnel.check_ip(@bypass_vpn_query) }
                    expect(bypass_vpn_result).to eq(vpn_ip)
                end

                # The rules apply again when it's turned back on
                PiaCtl.set_unstable("splitTunnelEnabled", true)
                bypass_vpn_result = Retriable.run(attempts: 5, delay: 1, expect: proc {|result| result != vpn_ip}) { SplitTunnel.check_ip(@bypass_vpn_query) }
                expect(bypass_vpn_result).not_to eq(vpn_ip)
                only_vpn_result = Retriable.run(attempts: 5, delay: 1, expect: vpn_ip) { SplitTunnel.check_ip(@only_vpn_query) }
                expect(only_vpn_result).to eq(vpn_ip)
            end
            it "When disconnected from VPN", :aggregate_failures do
                SplitTunnel.setup_split_tunnel_default_route(defaultTunnelAction)
                SplitTunnel.set_app_split_tunnel_rule(@os)
    
                # An app not specified in split tunnel rules should be able to connect to the internet when disconnected from VPN
                control_result =  Retriable.run(attempts: 5, delay: 1, expect: true) { SplitTunnel.can_connect(@control_query) }
                expect(control_result).to be_truthy
    
                # An app added to "Bypass VPN" should NOT be able to connect to the internet when disconnected from VPN
                only_vpn_result = Retriable.run(attempts: 5, delay: 1, expect: false) { SplitTunnel.can_connect(@only_vpn_query) }
                expect(only_vpn_result).to be_falsey

                # An app added to use "Only VPN" should be able to connect to the internet when disconnected from VPN
                bypass_vpn_result = Retriable.run(attempts: 5, delay: 1, expect: true) { SplitTunnel.can_connect(@bypass_vpn_query) }
                expect(bypass_vpn_result).to be_truthy 
            end
            it "When an \"Only VPN\" app opened its socket before connecting" do
                skip("Only applies to Windows") unless SystemUtil.windows?
                PiaCtl.disconnect unless PiaCtl.get("connectionstate") == "Disconnected"
                PiaCtl.set_unstable("splitTunnelEnabled", false)
                app = UdpSocketApp.new
                begin
                    # The app has to work before the rules apply
                    local_ip = app.wait_for_ip

                    SplitTunnel.setup_split_tunnel_default_route(defaultTunnelAction)
                    PiaCtl.set_unstable("splitTunnelRules", [{linkTarget: "", mode: "include", path: UdpSocketApp::PATH}])
                    PiaCtl.connect
                    sleep(2)

                    # Its traffic can be blocked or use the VPN, but can't go outside the VPN
                    expect(app.collect_ips(5)).not_to include(local_ip)
                ensure
                    app.stop
                end
            end
            {
                "split tunnel is turned off" => ["splitTunnelEnabled", false],
                "an \"Only VPN\" app is removed" => ["splitTunnelRules", []],
                "an \"Only VPN\" app is changed to \"Bypass VPN\"" =>
                    ["splitTunnelRules", [{linkTarget: "", mode: "exclude", path: UdpSocketApp::PATH}]]
            }.each do |change, (setting, value)|
                it "When #{change} while connected, the app is limited to the VPN until reconnecting", :aggregate_failures do
                    skip("Only applies to Windows") unless SystemUtil.windows?
                    PiaCtl.disconnect unless PiaCtl.get("connectionstate") == "Disconnected"
                    PiaCtl.set_unstable("splitTunnelEnabled", false)
                    local_ip = UdpSocketApp.run { |app| app.wait_for_ip }

                    SplitTunnel.setup_split_tunnel_default_route(defaultTunnelAction)
                    PiaCtl.set_unstable("splitTunnelRules", [{linkTarget: "", mode: "include", path: UdpSocketApp::PATH}])
                    PiaCtl.connect
                    UdpSocketApp.run do |app|
                        vpn_ip = app.wait_for_ip
                        expect(vpn_ip).not_to eq(local_ip)

                        PiaCtl.set_unstable(setting, value)
                        # The app still works, and only uses the VPN
                        expect(app.collect_ips(5).uniq).to eq([vpn_ip])
                        # That's also true if it's restarted
                        sleep(2)
                        UdpSocketApp.run do |restarted_app|
                            expect(restarted_app.wait_for_ip).to eq(vpn_ip)
                            expect(restarted_app.collect_ips(3).uniq).to eq([vpn_ip])
                        end
                    end

                    # The change applies after reconnecting.  Check this with
                    # the changes that let the app connect outside the VPN.
                    bypasses = value.is_a?(Array) && (value.any? || defaultTunnelAction == :bypassVpn)
                    if bypasses
                        PiaCtl.disconnect
                        PiaCtl.connect
                        sleep(2)
                        UdpSocketApp.run { |app| expect(app.wait_for_ip).to eq(local_ip) }
                    end
                end
            end
        end
    end
end
