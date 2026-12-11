#!/usr/bin/env python3
"""Independent SROS endpoint for the isolated worker integration fixture."""
import time
import rclpy
from rclpy.node import Node
from std_msgs.msg import UInt64

rclpy.init(args=['--ros-args','--enclave','/wros/observer','-p','start_type_description_service:=false'])
node=Node('wasmros_qualification',enable_rosout=False,start_parameter_services=False)
received=[]
node.create_subscription(UInt64,'/wros/test/ready/ack',lambda message:received.append(message.data),8)
publisher=node.create_publisher(UInt64,'/wros/test/ready/challenge',8)
until=time.monotonic()+40
while time.monotonic()<until and 42 not in received:
    message=UInt64();message.data=42;publisher.publish(message)
    rclpy.spin_once(node,timeout_sec=0.2)
node.destroy_node();rclpy.shutdown()
if 42 not in received:raise SystemExit('SROS observer did not receive exact acknowledgement')
print('PASS independent SROS observer received acknowledgement')
