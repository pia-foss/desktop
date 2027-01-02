require 'resolv'
require 'timeout'
require_relative 'command'
require_relative 'retry'

class SplitTunnel
    IP_CHECK_SERVICE_URL = "api.privateinternetaccess.com"
    IP_CHECK_SERVICE_URL_PATH = "#{IP_CHECK_SERVICE_URL}/api/client/status"

    def self.resolve_url_for_split_tunnelling
        # This method queries an ip checker with multiple ips, 
        # so that we can use one to bypass the vpn and one as a control
        addresses = Retriable.run(attempts: 3, delay: 0.75, expect: lambda {|output| output.length >= 2}) {
            puts "Finding IP addresses for #{IP_CHECK_SERVICE_URL}..."
            Resolv.getaddresses(IP_CHECK_SERVICE_URL)
        }
        if addresses.length < 2
            raise "Unexpected response from #{IP_CHECK_SERVICE_URL}\n" +
            "expected at least 2 ip addresses, got #{result.count}:\n" + result
        end
        return addresses[0], addresses[1]
    end

    def self.curl_for_ip_via_route(route)
        puts "curl #{IP_CHECK_SERVICE_URL_PATH} via #{route}..."
        output = Retriable.run(attempts: 3, delay: 0.75) { Command.execute_with_output("curl #{IP_CHECK_SERVICE_URL_PATH} --resolve *:80:#{route} --connect-timeout 30") }
        puts "Response: #{output}"
        JSON.parse(output)['ip']
    end

    def self.setup_split_tunnel_default_route(default_tunnel_action)
        puts "Enabling split tunneling..."
        PiaCtl.set_unstable("splitTunnelEnabled", true)
        puts "Setting Split tunneling to #{default_tunnel_action} by default."
        default_route = default_tunnel_action == :useVpn ? true : false
        PiaCtl.set_unstable("defaultRoute", default_route)
    end

    def self.bypass_vpn_for_ip(ip_address)
        puts "Setting #{ip_address} to bypass the VPN..."
        settings = [{mode: "exclude", subnet: ip_address}]
        PiaCtl.set_unstable("bypassSubnets", settings)
    end

    def self.set_app_split_tunnel_rule(os)
        if os == :windows
            only_vpn_path = self.find_wget
            where_curl = Command.execute_with_output("where curl").strip
            bypsass_vpn_path = where_curl.split("\n")[0]
        elsif os == :linux
            python_symlink  = Command.execute_with_output("which python3").strip
            only_vpn_path = Command.execute_with_output("readlink -f #{python_symlink}").strip
            bypsass_vpn_path = Command.execute_with_output("which curl").strip
        end

        only_vpn_rule = {linkTarget: "", mode: "include", path: "#{only_vpn_path}"}
        bypass_vpn_rule = {linkTarget: "", mode: "exclude", path: "#{bypsass_vpn_path}"}
        settings = [only_vpn_rule, bypass_vpn_rule]
        PiaCtl.set_unstable("splitTunnelRules", settings)
    end

    def self.get_queries(os)
        if os == :windows
            wget_path = self.find_wget
            only_vpn_query = "#{wget_path} -T 20 -t 5 -qO - #{IP_CHECK_SERVICE_URL_PATH}"
        elsif os == :linux
            only_vpn_query = "python3 -c \"import requests, time; time.sleep(1); print(requests.get(\'https://api.privateinternetaccess.com/api/client/status\').text)\""
        end
        bypass_vpn_query = "curl #{IP_CHECK_SERVICE_URL_PATH} --connect-timeout 10"
        control_query = "ruby -rnet/http -e \'puts Net::HTTP.get_response(URI(\"https://#{IP_CHECK_SERVICE_URL_PATH}\")).body\'"
        [only_vpn_query, bypass_vpn_query, control_query]
    end

    def self.check_ip(query)
        puts "Querying #{query}"
        output = Command.execute_with_output(query)
        JSON.parse(output.strip)['ip']
    end

    def self.can_connect(query)
        puts "Trying to connect via #{query}"
        Command.execute(query)
    end

    def self.find_wget
        ruby = Command.execute_with_output("where ruby")
        ruby_base = ruby.slice(0..(ruby.index('\bin')))
        Command.execute_with_output("where /R #{ruby_base} wget.exe").strip
    end
end

# A Windows app that keeps using the same UDP socket.  It asks a STUN server for
# its public IP address several times per second.
class UdpSocketApp
    PATH = "#{ENV['SystemRoot']}\\System32\\WindowsPowerShell\\v1.0\\powershell.exe"
    STUN_SERVER = "stun.cloudflare.com"
    STUN_PORT = 3478

    # Only look up the address once, before connecting.  Ruby keeps using the DNS
    # servers from its first lookup, and those are blocked once PIA connects.
    def self.server_ip
        @server_ip ||= Resolv.getaddresses(STUN_SERVER).find { |ip| ip =~ Resolv::IPv4::Regex }
    end

    def initialize
        script = <<~SCRIPT
            # Windows can't use the VPN's IP address for a few seconds after connecting
            while(!$udp) {
                try { $udp = New-Object Net.Sockets.UdpClient 0 } catch { Start-Sleep -Milliseconds 100 }
            }
            $udp.Client.ReceiveTimeout = 200
            $server = New-Object Net.IPEndPoint ([Net.IPAddress]::Parse('#{self.class.server_ip}')), #{STUN_PORT}
            # Binding request, with the magic cookie and a transaction ID
            [byte[]]$request = 0,1,0,0,0x21,0x12,0xA4,0x42,1,2,3,4,5,6,7,8,9,10,11,12
            while($true) {
                # These fail when the traffic is blocked
                try {
                    [void]$udp.Send($request, $request.Length, $server)
                    $from = $null
                    [Console]::WriteLine([BitConverter]::ToString($udp.Receive([ref]$from)).Replace('-', ''))
                } catch {}
                Start-Sleep -Milliseconds 100
            }
        SCRIPT
        encoded = [script.encode('UTF-16LE')].pack('m0')
        @io = IO.popen([PATH, '-NoProfile', '-EncodedCommand', encoded], err: File::NULL)
        @ips = Queue.new
        @thread = Thread.new do
            while (line = @io.gets)
                ip = self.class.parse_response([line.strip].pack('H*'))
                @ips << ip if ip
            end
        end
    end

    # Run the app during the block
    def self.run
        app = new
        yield app
    ensure
        app&.stop
    end

    # Get the IP address from a STUN response's XOR-MAPPED-ADDRESS attribute
    def self.parse_response(response)
        pos = 20
        while pos + 12 <= response.length
            type, length = response[pos, 4].unpack('nn')
            if type == 0x20
                return (response[pos + 8, 4].unpack1('N') ^ 0x2112A442).digits(256).reverse.join('.')
            end
            pos += 4 + (length + 3) / 4 * 4
        end
    end

    # Wait for a response
    def wait_for_ip(timeout = 15)
        Timeout.timeout(timeout) { @ips.pop }
    end

    # Get the IP addresses from all responses in the next few seconds
    def collect_ips(seconds)
        @ips.clear
        sleep(seconds)
        Array.new(@ips.size) { @ips.pop }
    end

    def stop
        Process.kill("KILL", @io.pid)
        @thread.join
        @io.close
    end
end